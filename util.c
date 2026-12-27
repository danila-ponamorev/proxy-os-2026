#define _GNU_SOURCE
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>

void log_error(const char *format, ...) {
    char buf[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    fprintf(stderr, "%s\n", buf);
}

int number(const char *text, unsigned long long *value) {
    if (!*text) {
        return 0;
    }
    *value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') {
            return 0;
        }
        unsigned digit = (unsigned)(*text - '0');
        if (*value > (ULLONG_MAX - digit) / 10) {
            return 0;
        }
        *value = *value * 10 + digit;
    }
    return 1;
}

int parse_port(const char *text, unsigned *port) {
    unsigned long long value;
    if (!number(text, &value) || value < 1 || value > 65535) {
        return 0;
    }
    *port = (unsigned)value;
    return 1;
}

int valid_value(const char *s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if ((c < 32 && c != '\t') || c == 127) {
            return 0;
        }
    }
    return 1;
}

char *trim(char *value) {
    value += strspn(value, " \t");
    size_t n = strlen(value);
    while (n && (value[n - 1] == ' ' || value[n - 1] == '\t')) {
        value[--n] = '\0';
    }
    return value;
}

int in_list(const char *list, const char *name) {
    size_t len = strlen(name);
    while (*list) {
        list += strspn(list, " \t,");
        const char *end = list + strcspn(list, ","), *last = end;
        while (last > list && (last[-1] == ' ' || last[-1] == '\t')) {
            --last;
        }
        if ((size_t)(last - list) == len && !strncasecmp(list, name, len)) {
            return 1;
        }
        list = end;
    }
    return 0;
}

ssize_t receive(int fd, char *buf, size_t size) {
    ssize_t n;
    do {
        n = recv(fd, buf, size, 0);
    } while (n < 0 && errno == EINTR);
    return n;
}

int send_all(int fd, const char *data, size_t size) {
    while (size) {
        ssize_t n = send(fd, data, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return 0;
        }
        data += n;
        size -= (size_t)n;
    }
    return 1;
}

int set_timeouts(int fd) {
    struct timeval timeout = {15, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0) {
        log_error("set socket timeouts: %s", strerror(errno));
        return 0;
    }
    return 1;
}

void error_reply(int fd, const char *status) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "HTTP/1.0 %s\r\nContent-Type: text/plain\r\n"
                     "Connection: close\r\nContent-Length: %zu\r\n\r\n%s\n", status, strlen(status) + 1, status);
    if (n < 0 || (size_t)n >= sizeof(buf)) {
        log_error("error reply '%s' does not fit into buffer", status);
        return;
    }
    if (!send_all(fd, buf, (size_t)n)) {
        log_error("send error reply '%s' to client: %s", status, strerror(errno));
    }
}