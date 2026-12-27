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
    if (n < 0 || (size_t)n >= space) {
        return 0;
    }
    out->used += (size_t)n;
    return 1;
}

/* Дочитывает данные из сокета до разделителя конца заголовков (\r\n\r\n). */
static const char *read_raw_head(int fd, Message *msg, int client, char **end_out) {
    const char *peer = client ? "client" : "upstream";
    const char *bad = client ? "400 Bad Request" : "502 Bad Gateway";
    *end_out = NULL;
    char *end;
    while (!(end = memmem(msg->data, msg->used, "\r\n\r\n", 4))) {
        if (msg->used >= HEAD_LIMIT) {
            log_error("%s head exceeds %d bytes", peer, HEAD_LIMIT);
            return client ? "431 Request Header Fields Too Large" : bad;
        }
        ssize_t n = receive(fd, msg->data + msg->used, 4096);
        if (n == 0 && client && !msg->used) {
            return NULL;
        }
        if (n == 0) {
            log_error("%s closed connection before end of head (%zu bytes read)", peer, msg->used);
            return bad;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            log_error("%s timed out while reading head", peer);
            return client ? "408 Request Timeout" : "504 Gateway Timeout";
        }
        if (n < 0) {
            log_error("read %s head: %s", peer, strerror(errno));
            return bad;
        }
        msg->used += (size_t)n;
    }
    *end_out = end;
    return NULL;
}

/* Разбирает и проверяет строки HTTP-заголовков после стартовой строки. */
static const char *parse_headers(Message *msg, char *line, const char *bad) {
    while (line) {
        char *next = strstr(line, "\r\n");
        if (next) {
            *next = '\0';
        }
        char *colon = strchr(line, ':');
        if (!colon) {
            log_error("header line without ':'");
            return bad;
        }
        if (colon == line) {
            log_error("header line with empty name");
            return bad;
        }
        *colon = '\0';
        size_t bad_at = strspn(line, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                     "0123456789!#$%&'*+-.^_`|~");
        if (line[bad_at]) {
            log_error("invalid character 0x%02x in header name", (unsigned char)line[bad_at]);
            return bad;
        }
        char *value = trim(colon + 1);
        if (!valid_value(value)) {
            log_error("invalid control character in value of header '%s'", line);
            return bad;
        }
        if (msg->count == HEAD_LIMIT / 4) {
            log_error("too many headers (limit %d)", HEAD_LIMIT / 4);
            return bad;
        }
        msg->headers[msg->count++] = (Header){line, value};
        line = next ? next + 2 : NULL;
    }
    return NULL;
}

const char *read_head(int fd, Message *msg, int client) {
    const char *peer = client ? "client" : "upstream";
    const char *bad = client ? "400 Bad Request" : "502 Bad Gateway";
    msg->count = msg->head_size = 0;
    char *end;
    const char *error = read_raw_head(fd, msg, client, &end);
    if (error || !end) {
        return error;
    }
    size_t length = (size_t)(end - msg->data);
    if (!length) {
        log_error("%s sent an empty start line", peer);
        return bad;
    }
    if (length + 4 > HEAD_LIMIT) {
        log_error("%s head exceeds %d bytes", peer, HEAD_LIMIT);
        return bad;
    }
    if (memchr(msg->data, '\0', length)) {
        log_error("%s head contains a NUL byte", peer);
        return bad;
    }
    msg->head_size = length + 4;
    *end = '\0';
    char *line = msg->data;
    char *next = strstr(line, "\r\n");
    if (next) {
        *next = '\0';
    }
    if (!valid_value(line)) {
        log_error("%s start line contains control characters", peer);
        return bad;
    }
    return next ? parse_headers(msg, next + 2, bad) : NULL;
}

int unique_header(const Message *msg, const char *name, const char **value) {
    *value = NULL;
    for (size_t i = 0; i < msg->count; ++i) {
        if (strcasecmp(msg->headers[i].name, name)) {
            continue;
        }
        if (*value) {
            log_error("duplicate header '%s'", name);
            return 0;
        }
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
        !unique_header(msg, "proxy-connection", &proxy_connection)) {
        return 0;
    }
    for (size_t i = 0; i < msg->count; ++i) {
        Header h = msg->headers[i];
        if (hop_header(h.name, connection, proxy_connection)) {
            continue;
        }
        if (!append(out, "%s: %s\r\n", h.name, h.value)) {
            log_error("forwarded headers do not fit into the output buffer");
            return 0;
        }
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
        if (!end) {
            log_error("unterminated IPv6 literal in request target");
            return 0;
        }
    } else {
        end = start + strcspn(start, ":");
    }
    size_t len = (size_t)(end - start);
    if (!len) {
        log_error("empty host name in request target");
        return 0;
    }
    memcpy(target->host, start, len);
    target->host[len] = '\0';
    if (*end == ']') {
        struct in6_addr addr;
        if (inet_pton(AF_INET6, target->host, &addr) != 1) {
            log_error("invalid IPv6 address '%s'", target->host);
            return 0;
        }
        ++end;
    } else {
        size_t bad_at = strspn(target->host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                             "0123456789-._");
        if (target->host[bad_at]) {
            log_error("invalid character 0x%02x in host name", (unsigned char)target->host[bad_at]);
            return 0;
        }
    }
    if (*end && *end != ':') {
        log_error("unexpected characters after host name in request target");
        return 0;
    }
    if (*end == ':' && !parse_port(end + 1, &target->port)) {
        log_error("invalid port in request target (expected 1..65535)");
        return 0;
    }
    return 1;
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
        if (*target->path == '?') {
            target->prefix = "/";
        }
    } else if (*url == '/' && host) {
        authority = host;
        len = strlen(host);
        target->path = url;
    } else {
        log_error("unsupported request target: expected absolute http:// URL, or a path with a Host header");
        return 0;
    }
    if (!len || len >= sizeof(target->authority)) {
        log_error("empty or too long host (%zu bytes)", len);
        return 0;
    }
    if (strchr(url, '#')) {
        log_error("fragment '#' in request target");
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)target->path; *p; ++p) {
        if (*p <= 32 || *p >= 127) {
            log_error("invalid byte 0x%02x in request path", *p);
            return 0;
        }
    }
    memcpy(target->authority, authority, len);
    target->authority[len] = '\0';
    return parse_authority(target);
}

const char *parse_request_line(char *line, const char **url_out) {
    char *save, *method = strtok_r(line, " \t", &save);
    char *url = strtok_r(NULL, " \t", &save), *version = strtok_r(NULL, " \t", &save);
    if (!method || !url || !version || strtok_r(NULL, " \t", &save)) {
        log_error("malformed request line: expected 'METHOD target HTTP/x.y'");
        return "400 Bad Request";
    }
    if (strcmp(version, "HTTP/1.0") && strcmp(version, "HTTP/1.1")) {
        log_error("unsupported HTTP version '%.32s'", version);
        return "505 HTTP Version Not Supported";
    }
    if (strcmp(method, "GET")) {
        log_error("unsupported method '%.32s' (only GET is supported)", method);
        return "501 Not Implemented";
    }
    *url_out = url;
    return NULL;
}

int build_request(const Message *msg, const char *url, Target *target, Output *request) {
    const char *length, *encoding, *host;
    unsigned long long body = 0;
    if (!unique_header(msg, "transfer-encoding", &encoding)) {
        return 0;
    }
    if (encoding) {
        log_error("request uses Transfer-Encoding, which is not supported");
        return 0;
    }
    if (!unique_header(msg, "content-length", &length)) {
        return 0;
    }
    if (length && !number(length, &body)) {
        log_error("invalid Content-Length '%.32s' in request", length);
        return 0;
    }
    if (length && body) {
        log_error("request body (Content-Length %llu) is not supported", body);
        return 0;
    }
    if (!unique_header(msg, "host", &host)) {
        return 0;
    }
    if (!target_of(url, host, target)) {
        return 0;
    }
    request->used = 0;
    if (!append(request, "GET %s%s HTTP/1.0\r\nHost: %s\r\n", target->prefix, target->path, target->authority)) {
        log_error("request line does not fit into the output buffer");
        return 0;
    }
    if (!forward_headers(msg, request)) {
        return 0;
    }
    if (!append(request, "Connection: close\r\n\r\n")) {
        log_error("request headers do not fit into the output buffer");
        return 0;
    }
    return 1;
}

int status_code(const char *line) {
    if (strncmp(line, "HTTP/1.0 ", 9) && strncmp(line, "HTTP/1.1 ", 9)) {
        return 0;
    }
    const char *code = line + 9;
    if (strspn(code, "0123456789") != 3 || (code[3] && code[3] != ' ')) {
        return 0;
    }
    int value = atoi(code);
    return value >= 100 && value <= 599 ? value : 0;
}

const char *read_response_head(int server, Message *msg, int *code_out) {
    const char *bad = "502 Bad Gateway";
    for (int i = 0; i < 8; ++i) {
        const char *error = read_head(server, msg, 0);
        if (error) {
            return error;
        }
        int code = status_code(msg->data);
        if (!code) {
            log_error("upstream sent an invalid status line '%.64s'", msg->data);
            return bad;
        }
        if (code == 101) {
            log_error("upstream answered 101 Switching Protocols, which is not supported");
            return bad;
        }
        if (code >= 200) {
            *code_out = code;
            return NULL;
        }
        msg->used -= msg->head_size;
        memmove(msg->data, msg->data + msg->head_size, msg->used);
    }
    log_error("upstream sent more than 8 interim (1xx) responses");
    return bad;
}

int build_response_head(const Message *msg, int code, Output *out,
                        int *has_length, unsigned long long *length_val) {
    const char *length, *encoding;
    *length_val = 0;
    if (!unique_header(msg, "transfer-encoding", &encoding)) {
        return 0;
    }
    if (encoding) {
        log_error("upstream response uses Transfer-Encoding, which is not supported");
        return 0;
    }
    if (!unique_header(msg, "content-length", &length)) {
        return 0;
    }
    if (length && !number(length, length_val)) {
        log_error("invalid Content-Length '%.32s' in upstream response", length);
        return 0;
    }
    *has_length = length != NULL;
    out->used = 0;
    if (!append(out, "HTTP/1.0 %s\r\n", msg->data + 9)) {
        log_error("response status line does not fit into the output buffer");
        return 0;
    }
    if (!forward_headers(msg, out)) {
        return 0;
    }
    if (!append(out, "Connection: close\r\n")) {
        log_error("response headers do not fit into the output buffer");
        return 0;
    }
    if (code == 205) {
        if (!append(out, "Content-Length: 0\r\n")) {
            log_error("response headers do not fit into the output buffer");
            return 0;
        }
    } else if (length && code != 204) {
        if (!append(out, "Content-Length: %llu\r\n", *length_val)) {
            log_error("response headers do not fit into the output buffer");
            return 0;
        }
    }
    if (!append(out, "\r\n")) {
        log_error("response headers do not fit into the output buffer");
        return 0;
    }
    return 1;
}