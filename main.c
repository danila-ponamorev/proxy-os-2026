#define _GNU_SOURCE
#include "server.h"
#include "util.h"

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

/* Разбирает аргументы командной строки; возвращает 0 (ОК), 1 (--help) или -1 (ошибка). */
static int parse_args(int argc, char **argv, unsigned *port, const char **bind_address, struct in_addr *addr) {
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        printf("Usage: %s [port [IPv4 bind address]]\n"
               "Defaults: 80, 127.0.0.1. GET over HTTP only; no caching.\n", argv[0]);
        return 1;
    }
    *port = 80;
    *bind_address = argc > 2 ? argv[2] : "127.0.0.1";
    if (argc > 3 || (argc > 1 && !parse_port(argv[1], port)) || inet_pton(AF_INET, *bind_address, addr) != 1) {
        fputs("Invalid arguments. See --help.\n", stderr);
        return -1;
    }
    return 0;
}

/* Блокирует SIGINT/SIGTERM и создаёт signalfd для их синхронного приёма. */
static int setup_signals(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) < 0) { perror("sigprocmask"); return -1; }
    int fd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (fd < 0) perror("signalfd");
    return fd;
}

/* Создаёт неблокирующий серверный TCP-сокет и переводит его в режим listen. */
static int create_listener(struct in_addr addr, unsigned port) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((unsigned short)port), .sin_addr = addr};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) { perror("socket"); return -1; }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) { perror("bind"); close(fd); return -1; }
    if (listen(fd, SOMAXCONN) < 0) { perror("listen"); close(fd); return -1; }
    return fd;
}

/* Инициализирует сервер, запускает цикл приёма подключений и освобождает signalfd. */
int main(int argc, char **argv) {
    unsigned port;
    const char *bind_address;
    struct in_addr addr;
    int arg_status = parse_args(argc, argv, &port, &bind_address, &addr);
    if (arg_status) return arg_status > 0 ? 0 : 2;

    int signals = setup_signals();
    if (signals < 0) return 1;
    int listener = create_listener(addr, port);
    if (listener < 0) {
        close(signals);
        return 1;
    }
    int result = run_server(listener, signals, bind_address, port);
    close(signals);
    return result;
}
