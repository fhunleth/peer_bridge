CC = gcc
CFLAGS = -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE
#CFLAGS += -DNDEBUG

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    # Required for cfmakeraw()
    CFLAGS += -D_DARWIN_C_SOURCE
endif

TARGETS = peer_bridge
SOURCES = peer_bridge.c comm.c
OBJECTS = $(SOURCES:.c=.o)

.PHONY: all clean check

all: $(TARGETS)

peer_bridge: $(OBJECTS)
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJECTS) $(TARGETS)
