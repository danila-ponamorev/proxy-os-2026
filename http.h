#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#define HEAD_LIMIT 32768

typedef struct {
    const char *name, *value;
} Header;

typedef struct {
    char data[HEAD_LIMIT + 4096];
    size_t used, head_size, count;
    Header headers[HEAD_LIMIT / 4];
} Message;

typedef struct {
    char data[2 * HEAD_LIMIT + 2048];
    size_t used;
} Output;

typedef struct {
    char authority[1024], host[1024];
    unsigned port;
    const char *path, *prefix;
} Target;

/* Форматирует и добавляет текст в выходной буфер. */
int append(Output *out, const char *format, ...);

/* Считывает и разбирает стартовую строку и заголовки HTTP-сообщения. */
const char *read_head(int fd, Message *msg, int client);

/* Находит единственный заголовок по имени; при дубликатах возвращает 0. */
int unique_header(const Message *msg, const char *name, const char **value);

/* Переносит допустимые заголовки из сообщения в буфер отправки. */
int forward_headers(const Message *msg, Output *out);

/* Выделяет целевой сервер, порт и путь из URL запроса и заголовка Host. */
int target_of(const char *url, const char *host, Target *target);

/* Проверяет метод, URL и версию протокола в стартовой строке запроса клиента. */
const char *parse_request_line(char *line, const char **url_out);

/* Валидирует заголовки и собирает HTTP/1.0-запрос для upstream-сервера. */
int build_request(const Message *msg, const char *url, Target *target, Output *request);

/* Извлекает и проверяет HTTP-код из статусной строки ответа. */
int status_code(const char *line);

/* Читает заголовки финального ответа сервера, пропуская промежуточные 1xx. */
const char *read_response_head(int server, Message *msg, int *code_out);

/* Формирует заголовки HTTP/1.0-ответа для клиента и извлекает Content-Length. */
int build_response_head(const Message *msg, int code, Output *out,
                        int *has_length, unsigned long long *length_val);

#endif