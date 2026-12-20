CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -pthread
LDFLAGS ?= -pthread

SRCS = main.c server.c proxy.c http.c util.c
OBJS = $(SRCS:.c=.o)
TARGET = proxy

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

main.o: main.c server.h util.h
server.o: server.c server.h proxy.h util.h
proxy.o: proxy.c proxy.h http.h server.h util.h
http.o: http.c http.h util.h
util.o: util.c util.h

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: clean