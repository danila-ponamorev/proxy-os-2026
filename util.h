#ifndef UTIL_H
#define UTIL_H

#include <stddef.h>
#include <sys/types.h>

/* Печатает диагностическое сообщение об ошибке в stderr (одной строкой, атомарно для потоков). */
void log_error(const char *format, ...);

/* Разбирает беззнаковое целое число из десятичной строки. */
int number(const char *text, unsigned long long *value);

/* Разбирает и проверяет номер TCP-порта (1..65535). */
int parse_port(const char *text, unsigned *port);

/* Проверяет отсутствие запрещённых управляющих символов в строке HTTP. */
int valid_value(const char *s);

/* Удаляет пробелы и табуляции по краям строки на месте. */
char *trim(char *value);

/* Проверяет наличие токена name в списке значений через запятую. */
int in_list(const char *list, const char *name);

/* Читает данные из сокета с повтором при прерывании сигналом (EINTR). */
ssize_t receive(int fd, char *buf, size_t size);

/* Отправляет весь буфер в сокет, обрабатывая частичную запись и EINTR. */
int send_all(int fd, const char *data, size_t size);

/* Устанавливает таймауты приёма и передачи на сокете (15 секунд); при ошибке пишет в лог и возвращает 0. */
int set_timeouts(int fd);

/* Отправляет клиенту короткий HTTP/1.0-ответ с кодом ошибки. */
void error_reply(int fd, const char *status);

#endif