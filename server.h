#ifndef SERVER_H
#define SERVER_H

typedef struct Socket {
    int fd;
    struct Socket *next;
} Socket;

/* Добавляет сокет в глобальный список активных, если не идёт остановка сервера. */
int track_socket(Socket *sock);

/* Удаляет сокет из глобального списка и закрывает его файловый дескриптор. */
void close_tracked_socket(Socket *sock);

/* Запускает цикл приёма подключений и выполняет корректную остановку потоков. */
int run_server(int listener, int signals, const char *bind_address, unsigned port);

#endif
