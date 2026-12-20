#ifndef PROXY_H
#define PROXY_H

/* Обрабатывает один входящий HTTP-запрос от клиента. */
const char *handle_client(int fd);

#endif
