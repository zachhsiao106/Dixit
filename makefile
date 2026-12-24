# ============================================================================
# 網路程式設計 期末專題：妙語說書人 (Dixit Online in Pure C) Makefile
# 第六組：王屹閎 (113550169)、蕭立喆 (113550106)
# 指導教授：嚴力行 教授 (Prof. Li-Hsing Yen)
# ============================================================================

CC = gcc
CFLAGS = -std=c11 -O2 -Wall -Wextra -pthread

TARGETS = server client new_client gui_server gui_client

all: $(TARGETS)

server: server.c protocol.h
	$(CC) $(CFLAGS) server.c -o server

client: client.c protocol.h
	$(CC) $(CFLAGS) client.c -o client

new_client: new_client.c protocol.h
	$(CC) $(CFLAGS) new_client.c -o new_client

gui_server: gui_server.c protocol.h
	$(CC) $(CFLAGS) gui_server.c -o gui_server

gui_client: gui_client.c protocol.h
	$(CC) $(CFLAGS) gui_client.c -o gui_client $(shell pkg-config --cflags --libs gtk+-3.0)

clean:
	rm -f $(TARGETS) server.cpp client.cpp
	rm -rf saves