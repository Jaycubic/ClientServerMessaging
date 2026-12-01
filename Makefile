CC      ?= gcc
CFLAGS  ?= -std=gnu11 -Wall -Wextra -Werror -O2 -g
SAN     ?=
CFLAGS  += -Isrc -pthread $(SAN)
LDFLAGS += -pthread $(SAN)

BUILD   := build
# Storage backend: sqlite (default, vendored amalgamation) or file (flat log).
DB      ?= sqlite
CORE_SRC := src/net.c src/session.c src/stats.c src/log.c src/users.c src/commands.c \
            src/client_handler.c
CORE_OBJ := $(CORE_SRC:src/%.c=$(BUILD)/%.o)
ifeq ($(DB),sqlite)
DB_OBJ  := $(BUILD)/db_sqlite.o $(BUILD)/sqlite3.o
else
DB_OBJ  := $(BUILD)/db_file.o
endif
LIB_OBJ := $(CORE_OBJ) $(DB_OBJ)

UNIT_TESTS := $(BUILD)/test_cli $(BUILD)/test_db_file $(BUILD)/test_db_sqlite $(BUILD)/test_net $(BUILD)/test_session $(BUILD)/test_commands

.PHONY: all test unit integration tsan asan clean

all: $(BUILD)/server $(BUILD)/client

$(BUILD)/%.o: src/%.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# SQLite is third-party code: build it without our -Werror, thread-safe, no dlopen.
$(BUILD)/sqlite3.o: third_party/sqlite/sqlite3.c | $(BUILD)
	$(CC) -O2 -DSQLITE_THREADSAFE=1 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DEFAULT_MEMSTATUS=0 \
	    -w -Ithird_party/sqlite -c $< -o $@ $(SAN)

$(BUILD)/db_sqlite.o: src/db_sqlite.c $(wildcard src/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -Ithird_party/sqlite -c $< -o $@

$(BUILD)/test_db_file: tests/test_db_file.c $(CORE_OBJ) $(BUILD)/db_file.o $(wildcard tests/*.h)
	$(CC) $(CFLAGS) -Itests tests/test_db_file.c $(CORE_OBJ) $(BUILD)/db_file.o -o $@ $(LDFLAGS)

$(BUILD)/test_db_sqlite: tests/test_db_sqlite.c $(CORE_OBJ) $(BUILD)/db_sqlite.o $(BUILD)/sqlite3.o $(wildcard tests/*.h)
	$(CC) $(CFLAGS) -Itests tests/test_db_sqlite.c $(CORE_OBJ) $(BUILD)/db_sqlite.o $(BUILD)/sqlite3.o -o $@ $(LDFLAGS)

$(BUILD)/server: src/server.c $(LIB_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/client: client/client.c client/cli.c $(BUILD)/net.o $(wildcard client/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -Iclient client/client.c client/cli.c $(BUILD)/net.o -o $@ $(LDFLAGS)

$(BUILD)/test_cli: tests/test_cli.c client/cli.c $(wildcard tests/*.h client/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -Itests -Iclient tests/test_cli.c client/cli.c -o $@ $(LDFLAGS)

$(BUILD)/test_%: tests/test_%.c $(LIB_OBJ) $(wildcard tests/*.h)
	$(CC) $(CFLAGS) -Itests $< $(LIB_OBJ) -o $@ $(LDFLAGS)

$(BUILD):
	mkdir -p $(BUILD)

unit: $(UNIT_TESTS)
	@for t in $(UNIT_TESTS); do echo "== $$t"; $$t || exit 1; done

integration: all
	python3 tests/integration.py -v
	python3 tests/e2e_client.py -v
	python3 tests/web_gateway.py -v

test: unit integration

# Rebuild everything with a sanitizer and run the whole suite.
tsan:
	$(MAKE) clean
	$(MAKE) SAN=-fsanitize=thread test
asan:
	$(MAKE) clean
	$(MAKE) SAN="-fsanitize=address,undefined -fno-omit-frame-pointer" test

clean:
	rm -rf $(BUILD)
