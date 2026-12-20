#define _GNU_SOURCE
#include "http.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

int append(Output *out, const char *format, ...) {
    va_list args;
    va_start(args, format);
    size_t space = sizeof(out->data) - out->used;
    int n = vsnprintf(out->data + out->used, space, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= space) return 0;
    out->used += (size_t)n;
    return 1;
}

/* Дочитывает данные из сокета до разделителя конца заголовков (\r\n\r\n). */
static const char *read_raw_head(int fd, Message *msg, int client, char **end_out) {
    const char *bad = client ? "400 Bad Request" : "502 Bad Gateway";
    *end_out = NULL;
    char *end;
    while (!(end = memmem(msg->data, msg->used, "\r\n\r\n", 4))) {
        if (msg->used >= HEAD_LIMIT)
            return client ? "431 Request Header Fields Too Large" : bad;
        ssize_t n = receive(fd, msg->data + msg->used, 4096);
        if (n == 0 && client && !msg->used) return NULL;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return client ? "408 Request Timeout" : "504 Gateway Timeout";
        if (n <= 0) return bad;
        msg->used += (size_t)n;
    }
    *end_out = end;
    return NULL;
}

/* Разбирает и проверяет строки HTTP-заголовков после стартовой строки. */
static const char *parse_headers(Message *msg, char *line, const char *bad) {
    while (line) {
        char *next = strstr(line, "\r\n");
        if (next) *next = '\0';
        char *colon = strchr(line, ':');
        if (!colon || colon == line) return bad;
        *colon = '\0';
        if (line[strspn(line, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                             "0123456789!#$%&'*+-.^_`|~")]) return bad;
        char *value = trim(colon + 1);
        if (!valid_value(value) || msg->count == HEAD_LIMIT / 4) return bad;
        msg->headers[msg->count++] = (Header){line, value};
        line = next ? next + 2 : NULL;
    }
    return NULL;
}

const char *read_head(int fd, Message *msg, int client) {
    const char *bad = client ? "400 Bad Request" : "502 Bad Gateway";
    msg->count = msg->head_size = 0;
    char *end;
    const char *error = read_raw_head(fd, msg, client, &end);
    if (error || !end) return error;
    size_t length = (size_t)(end - msg->data);
    if (!length || length + 4 > HEAD_LIMIT || memchr(msg->data, '\0', length)) return bad;
    msg->head_size = length + 4;
    *end = '\0';
    char *line = msg->data;
    char *next = strstr(line, "\r\n");
    if (next) *next = '\0';
    if (!valid_value(line)) return bad;
    return next ? parse_headers(msg, next + 2, bad) : NULL;
}

int unique_header(const Message *msg, const char *name, const char **value) {
    *value = NULL;
    for (size_t i = 0; i < msg->count; ++i) {
        if (strcasecmp(msg->headers[i].name, name)) continue;
        if (*value) return 0;
        *value = msg->headers[i].value;
    }
    return 1;
}

/* Определяет, должен ли заголовок отбрасываться при проксировании. */
static int hop_header(const char *name, const char *connection, const char *proxy_connection) {
    return in_list("connection,proxy-connection,keep-alive,te,trailer,transfer-encoding,upgrade,"
                   "proxy-authorization,proxy-authenticate,host,content-length", name) ||
           (connection && in_list(connection, name)) ||
           (proxy_connection && in_list(proxy_connection, name));
}

int forward_headers(const Message *msg, Output *out) {
    const char *connection, *proxy_connection;
    if (!unique_header(msg, "connection", &connection) ||
        !unique_header(msg, "proxy-connection", &proxy_connection)) return 0;
    for (size_t i = 0; i < msg->count; ++i) {
        Header h = msg->headers[i];
        if (!hop_header(h.name, connection, proxy_connection) && !append(out, "%s: %s\r\n", h.name, h.value))
            return 0;
    }
    return 1;
}

/* Извлекает имя хоста (IPv6 или домен/IPv4) и необязательный порт из authority. */
static int parse_authority(Target *target) {
    const char *start = target->authority;
    const char *end;
    if (*start == '[') {
        ++start;
        end = strchr(start, ']');
        if (!end) return 0;
    } else {
        end = start + strcspn(start, ":");
    }
    size_t len = (size_t)(end - start);
    if (!len) return 0;
    memcpy(target->host, start, len);
    target->host[len] = '\0';
    if (*end == ']') {
        struct in6_addr addr;
        if (inet_pton(AF_INET6, target->host, &addr) != 1) return 0;
        ++end;
    } else if (target->host[strspn(target->host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                               "0123456789-._")]) return 0;
    return !*end || (*end == ':' && parse_port(end + 1, &target->port));
}

int target_of(const char *url, const char *host, Target *target) {
    const char *authority;
    size_t len;
    target->port = 80;
    target->prefix = "";
    if (!strncasecmp(url, "http://", 7)) {
        authority = url + 7;
        len = strcspn(authority, "/?");
        target->path = authority[len] ? authority + len : "/";
        if (*target->path == '?') target->prefix = "/";
    } else if (*url == '/' && host) {
        authority = host;
        len = strlen(host);
        target->path = url;
    } else return 0;
    if (!len || len >= sizeof(target->authority) || strchr(url, '#')) return 0;
    for (const unsigned char *p = (const unsigned char *)target->path; *p; ++p)
        if (*p <= 32 || *p >= 127) return 0;
    memcpy(target->authority, authority, len);
    target->authority[len] = '\0';
    return parse_authority(target);
}

const char *parse_request_line(char *line, const char **url_out) {
    char *save, *method = strtok_r(line, " \t", &save);
    char *url = strtok_r(NULL, " \t", &save), *version = strtok_r(NULL, " \t", &save);
    if (!method || !url || !version || strtok_r(NULL, " \t", &save)) return "400 Bad Request";
    if (strcmp(version, "HTTP/1.0") && strcmp(version, "HTTP/1.1")) return "505 HTTP Version Not Supported";
    if (strcmp(method, "GET")) return "501 Not Implemented";
    *url_out = url;
    return NULL;
}

int build_request(const Message *msg, const char *url, Target *target, Output *request) {
    const char *length, *encoding, *host;
    unsigned long long body;
    if (!unique_header(msg, "transfer-encoding", &encoding) || encoding ||
        !unique_header(msg, "content-length", &length) || (length && (!number(length, &body) || body)) ||
        !unique_header(msg, "host", &host) || !target_of(url, host, target)) return 0;
    request->used = 0;
    return append(request, "GET %s%s HTTP/1.0\r\nHost: %s\r\n", target->prefix, target->path, target->authority) &&
           forward_headers(msg, request) &&
           append(request, "Connection: close\r\n\r\n");
}

int status_code(const char *line) {
    if (strncmp(line, "HTTP/1.0 ", 9) && strncmp(line, "HTTP/1.1 ", 9)) return 0;
    const char *code = line + 9;
    if (strspn(code, "0123456789") != 3 || (code[3] && code[3] != ' ')) return 0;
    int value = atoi(code);
    return value >= 100 && value <= 599 ? value : 0;
}

const char *read_response_head(int server, Message *msg, int *code_out) {
    const char *bad = "502 Bad Gateway";
    for (int i = 0; i < 8; ++i) {
        const char *error = read_head(server, msg, 0);
        if (error) return error;
        int code = status_code(msg->data);
        if (!code || code == 101) return bad;
        if (code >= 200) {
            *code_out = code;
            return NULL;
        }
        msg->used -= msg->head_size;
        memmove(msg->data, msg->data + msg->head_size, msg->used);
    }
    return bad;
}

int build_response_head(const Message *msg, int code, Output *out,
                        int *has_length, unsigned long long *length_val) {
    const char *length, *encoding;
    *length_val = 0;
    if (!unique_header(msg, "transfer-encoding", &encoding) || encoding ||
        !unique_header(msg, "content-length", &length) || (length && !number(length, length_val)))
        return 0;
    *has_length = length != NULL;
    out->used = 0;
    if (!append(out, "HTTP/1.0 %s\r\n", msg->data + 9) || !forward_headers(msg, out) ||
        !append(out, "Connection: close\r\n")) return 0;
    if (code == 205) {
        if (!append(out, "Content-Length: 0\r\n")) return 0;
    } else if (length && code != 204 && !append(out, "Content-Length: %llu\r\n", *length_val)) {
        return 0;
    }
    return append(out, "\r\n");
}
