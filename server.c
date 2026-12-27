#define _GNU_SOURCE
#include "server.h"
#include "proxy.h"
#include "util.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* Защищает sockets, sessions, stopping и waiting_for_fd. Только быстрые операции; syscalls, malloc и I/O — вне lock. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t finished = PTHREAD_COND_INITIALIZER;
static Socket *sockets;
static unsigned sessions;
static int stopping, waiting_for_fd, capacity_fd;

int track_socket(Socket *sock) {
    pthread_mutex_lock(&lock);
    int ok = !stopping;
    if (ok) {
        sock->next = sockets;
        sockets = sock;
    }
    pthread_mutex_unlock(&lock);
    return ok;
}

void close_tracked_socket(Socket *sock) {
    pthread_mutex_lock(&lock);
    Socket **link = &sockets;
    while (*link != sock) {
        link = &(*link)->next;
    }
    *link = sock->next;
    close(sock->fd);
    pthread_mutex_unlock(&lock);
}

/*
 * Учитывает завершение сессии: уменьшает счётчик, будит stop_workers и, если приём стоял
 * из-за EMFILE, возвращает в poll дескриптор capacity_fd. eventfd_write остаётся под lock:
 * иначе поток приёма мог бы закрыть capacity_fd раньше, чем мы в него запишем.
 */
static void end_session(void) {
    pthread_mutex_lock(&lock);
    --sessions;
    if (waiting_for_fd) {
        waiting_for_fd = 0;
        eventfd_write(capacity_fd, 1);
    }
    pthread_cond_signal(&finished);
    pthread_mutex_unlock(&lock);
}

/* Точка входа рабочего потока: обслуживает клиента и освобождает ресурсы. */
static void *worker(void *arg) {
    Socket *client = arg;
    set_timeouts(client->fd);
    handle_client(client->fd);
    close_tracked_socket(client);
    free(client);
    end_session();
    return NULL;
}

/* Прерывает активные сокеты и ждёт завершения рабочих потоков (до 3 секунд). */
static void stop_workers(void) {
    pthread_mutex_lock(&lock);
    stopping = 1;
    for (Socket *s = sockets; s; s = s->next) {
        shutdown(s->fd, SHUT_RDWR);
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 3;
    while (sessions) {
        int error = pthread_cond_timedwait(&finished, &lock, &deadline);
        if (error && sessions) {
            log_error("shutdown deadline exceeded: %u sessions still running", sessions);
            _Exit(1);
        }
    }
    pthread_mutex_unlock(&lock);
}

/* Ставит приём на паузу, если есть активные сессии: их завершение освободит дескриптор. */
static int pause_accepting(void) {
    pthread_mutex_lock(&lock);
    int wait = sessions > 0;
    if (wait) {
        waiting_for_fd = 1;
    }
    pthread_mutex_unlock(&lock);
    return wait;
}

/* Принимает одно клиентское подключение и запускает для него поток worker. */
static int accept_one(int listener, struct pollfd *listener_pfd, const pthread_attr_t *attr) {
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) {
        int error = errno;
        if (error == EINTR || error == EAGAIN || error == ECONNABORTED) {
            return 0;
        }
        if (error == EMFILE && pause_accepting()) {
            log_error("accept: out of file descriptors, pausing until a session ends");
            listener_pfd->fd = -1;
            return 0;
        }
        log_error("accept: %s", strerror(error));
        return -1;
    }
    Socket *client = malloc(sizeof(*client));
    if (!client) {
        close(fd);
        log_error("create session: %s", strerror(ENOMEM));
        return 0;
    }
    *client = (Socket){fd, NULL};
    pthread_mutex_lock(&lock);
    client->next = sockets;
    sockets = client;
    ++sessions;
    pthread_mutex_unlock(&lock);
    pthread_t thread;
    int error = pthread_create(&thread, attr, worker, client);
    if (error) {
        log_error("create session: %s", strerror(error));
        close_tracked_socket(client);
        free(client);
        end_session();
    }
    return 0;
}

/* Основной цикл poll: обработка сигналов остановки, лимита fd и новых клиентов. */
static int accept_clients(int listener, int signals, const pthread_attr_t *attr) {
    struct pollfd fds[] = {{signals, POLLIN, 0}, {listener, POLLIN, 0}, {capacity_fd, POLLIN, 0}};
    for (;;) {
        if (poll(fds, 3, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_error("poll: %s", strerror(errno));
            return 1;
        }
        if (fds[0].revents) {
            log_error("signal received, shutting down");
            return 0;
        }
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            log_error("listening socket failed (revents 0x%x)", (unsigned)fds[1].revents);
            return 1;
        }
        if (fds[2].revents & POLLIN) {
            eventfd_t count;
            if (eventfd_read(capacity_fd, &count) < 0) {
                log_error("capacity eventfd read: %s", strerror(errno));
                return 1;
            }
            fds[1].fd = listener;
        }
        if ((fds[1].revents & POLLIN) && accept_one(listener, &fds[1], attr) < 0) {
            return 1;
        }
    }
}

int run_server(int listener, int signals, const char *bind_address, unsigned port) {
    capacity_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (capacity_fd < 0) {
        log_error("eventfd: %s", strerror(errno));
        close(listener);
        return 1;
    }
    pthread_attr_t attr;
    int error = pthread_attr_init(&attr);
    if (error) {
        log_error("pthread_attr_init: %s", strerror(error));
        close(listener);
        close(capacity_fd);
        return 1;
    }
    error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (error) {
        log_error("pthread_attr_setdetachstate: %s", strerror(error));
        pthread_attr_destroy(&attr);
        close(listener);
        close(capacity_fd);
        return 1;
    }
    printf("Listening on %s:%u\n", bind_address, port);
    fflush(stdout);
    int result = accept_clients(listener, signals, &attr);
    close(listener);
    stop_workers();
    pthread_attr_destroy(&attr);
    close(capacity_fd);
    return result;
}