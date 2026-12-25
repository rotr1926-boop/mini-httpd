CC ?= cc
CFLAGS ?= -O2 -g

WARNINGS := -Wall -Wextra -Wpedantic -Wshadow
BASE_FLAGS := -std=c11 $(WARNINGS) -pthread -D_GNU_SOURCE $(CFLAGS)
SAN_FLAGS := -std=c11 $(WARNINGS) -pthread -D_GNU_SOURCE $(CFLAGS) \
             -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
             -fno-sanitize-recover=all
LDFLAGS ?=

BUILD := build
SAN_BUILD := build-san
BIN := mini-httpd
SAN_BIN := mini-httpd-san

SRCS := src/main.c src/server.c src/http.c src/path.c src/mime.c
LIB_SRCS := src/server.c src/http.c src/path.c src/mime.c

OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))
LIB_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(LIB_SRCS))
UNIT_BIN := $(BUILD)/test_unit

SAN_OBJS := $(patsubst src/%.c,$(SAN_BUILD)/%.o,$(SRCS))
SAN_LIB_OBJS := $(patsubst src/%.c,$(SAN_BUILD)/%.o,$(LIB_SRCS))
SAN_UNIT_BIN := $(SAN_BUILD)/test_unit

SAN_ENV := ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
           UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1

.PHONY: all test test-san clean bench

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(BASE_FLAGS) $(LDFLAGS) -o $@ $(OBJS)

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(BASE_FLAGS) -MMD -MP -c $< -o $@

$(BUILD)/test_unit: tests/unit/test_unit.c $(LIB_OBJS) | $(BUILD)
	$(CC) $(BASE_FLAGS) -Isrc -MMD -MP -o $@ tests/unit/test_unit.c $(LIB_OBJS)

$(BUILD):
	mkdir -p $(BUILD)

$(SAN_BIN): $(SAN_OBJS)
	$(CC) $(SAN_FLAGS) $(LDFLAGS) -o $@ $(SAN_OBJS)

$(SAN_BUILD)/%.o: src/%.c | $(SAN_BUILD)
	$(CC) $(SAN_FLAGS) -MMD -MP -c $< -o $@

$(SAN_BUILD)/test_unit: tests/unit/test_unit.c $(SAN_LIB_OBJS) | $(SAN_BUILD)
	$(CC) $(SAN_FLAGS) -Isrc -MMD -MP -o $@ tests/unit/test_unit.c $(SAN_LIB_OBJS)

$(SAN_BUILD):
	mkdir -p $(SAN_BUILD)

test: $(BIN) $(UNIT_BIN)
	./$(UNIT_BIN)
	MINI_HTTPD_BIN=./$(BIN) python3 tests/integration/test_http.py

test-san: $(SAN_BIN) $(SAN_UNIT_BIN)
	$(SAN_ENV) ./$(SAN_UNIT_BIN)
	$(SAN_ENV) MINI_HTTPD_BIN=./$(SAN_BIN) python3 tests/integration/test_http.py

bench: $(BIN)
	./scripts/bench.sh

clean:
	rm -rf $(BUILD) $(SAN_BUILD) $(BIN) $(SAN_BIN) tests/__pycache__ \
	       tests/integration/__pycache__

-include $(OBJS:.o=.d) $(UNIT_BIN).d $(SAN_OBJS:.o=.d) $(SAN_UNIT_BIN).d
