CC = gcc
CFLAGS = -Wall -Wextra -std=c99 -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE

TARGETS = test_peer_bridge
SOURCES = test_peer_bridge.c
OBJECTS = $(SOURCES:.c=.o)

.PHONY: all clean check

all: $(TARGETS)

test_peer_bridge: test_peer_bridge.o
	$(CC) $(CFLAGS) -o $@ $<

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

check: test_peer_bridge
	@echo "========================================"
	@echo "Running all peer_bridge tests"
	@echo "========================================"
	@echo ""
	./run_tests.sh
	@echo ""
	@echo "========================================"
	@echo "Running error injection verification"
	@echo "========================================"
	@echo ""
	./verify_errors.sh
	@echo ""
	@echo "========================================"
	@echo "All test suites completed successfully!"
	@echo "========================================"

clean:
	rm -f $(OBJECTS) $(TARGETS)
