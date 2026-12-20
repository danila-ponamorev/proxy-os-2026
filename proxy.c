#define _GNU_SOURCE
#include "proxy.h"
#include "http.h"
#include "server.h"
#include "util.h"

#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#define IO_BLOCK 16384

/* Пересылает тело ответа от сервера клиенту (сначала остаток буфера, затем поток). */
static void relay_body(int client, int server, const Message *msg, int has_length, unsigned long long left) {
    size_t initial = msg->used - msg->head_size;
    if (has_length && left < initial) initial = (size_t)left;
    if (!send_all(client, msg->data + msg->head_size, initial)) return;
    if (has_length) left -= initial;
    char buf[IO_BLOCK];
    while (!has_length || left) {
        size_t size = has_length && left < sizeof(buf) ? (size_t)left : sizeof(buf);
        ssize_t n = receive(server, buf, size);
        if (n <= 0 || !send_all(client, buf, (size_t)n)) break;
        if (has_length) left -= (size_t)n;
    }
}

/* Принимает ответ от upstream-сервера и ретранслирует его клиенту. */
static const char *relay(int client, int server) {
    const char *bad = "502 Bad Gateway";
    Message msg;
    msg.used = 0;
    int code = 0;
    const char *error = read_response_head(server, &msg, &code);
    if (error) return error;
    Output out;
    int has_length = 0;
    unsigned long long left = 0;
    if (!build_response_head(&msg, code, &out, &has_length, &left)) return bad;
    if (!send_all(client, out.data, out.used) || code == 204 || code == 205 || code == 304) return NULL;
    relay_body(client, server, &msg, has_length, left);
    return NULL;
}

/* Подключается к одному из адресов цели; возвращает 1 (успех), 0 (повторить) или -1 (стоп). */
static int connect_upstream(const struct addrinfo *addr, Socket *server, const char **error) {
    *server = (Socket){socket(addr->ai_family, addr->ai_socktype | SOCK_CLOEXEC, addr->ai_protocol), NULL};
    if (server->fd < 0) return 0;
    if (!track_socket(server)) {
        close(server->fd);
        *error = NULL;
        return -1;
    }
    set_timeouts(server->fd);
    if (connect(server->fd, addr->ai_addr, addr->ai_addrlen) == -1) {
        if (errno == EINPROGRESS || errno == ETIMEDOUT) *error = "504 Gateway Timeout";
        close_tracked_socket(server);
        return 0;
    }
    return 1;
}

/* Разрешает адрес цели, отправляет запрос и ретранслирует ответ клиенту. */
static const char *fetch(int client, const Target *target, const Output *request) {
    char service[6];
    snprintf(service, sizeof(service), "%u", target->port);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICSERV};
    struct addrinfo *addresses;
    const char *bad = "502 Bad Gateway", *error = bad;
    if (getaddrinfo(target->host, service, &hints, &addresses)) return bad;
    for (struct addrinfo *addr = addresses; addr; addr = addr->ai_next) {
        Socket server;
        int state = connect_upstream(addr, &server, &error);
        if (state < 0) break;
        if (!state) continue;
        error = send_all(server.fd, request->data, request->used) ? relay(client, server.fd) : bad;
        close_tracked_socket(&server);
        break;
    }
    freeaddrinfo(addresses);
    return error;
}

const char *handle_client(int fd) {
    Message msg;
    msg.used = 0;
    const char *error = read_head(fd, &msg, 1);
    if (error || !msg.head_size) return error;
    const char *url;
    error = parse_request_line(msg.data, &url);
    if (error) return error;
    Target target;
    Output request;
    if (!build_request(&msg, url, &target, &request)) return "400 Bad Request";
    return fetch(fd, &target, &request);
}