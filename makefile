CC = gcc
CFLAGS = -std=c11 -O2 -Wall -Wextra -pthread

TARGETS = server client

all: $(TARGETS)

server: server.c protocol.h
	$(CC) $(CFLAGS) server.c -o server

client: client.c protocol.h
	$(CC) $(CFLAGS) client.c -o client $(shell pkg-config --cflags --libs gtk+-3.0)

clean:
	rm -f $(TARGETS)
	rm -rf saves
