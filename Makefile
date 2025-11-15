CC = gcc
CFLAGS = -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    # Required for cfmakeraw()
    CFLAGS += -D_DARWIN_C_SOURCE
endif

TARGETS = peer_bridge test_peer_bridge
SOURCES = peer_bridge.c test_peer_bridge.c
OBJECTS = $(SOURCES:.c=.o)

.PHONY: all clean check

all: $(TARGETS)

peer_bridge: peer_bridge.o
	$(CC) $(CFLAGS) -o $@ $<

test_peer_bridge: test_peer_bridge.o
	$(CC) $(CFLAGS) -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

check: test_peer_bridge peer_bridge
	./test_peer_bridge

clean:
	rm -f $(OBJECTS) $(TARGETS)
