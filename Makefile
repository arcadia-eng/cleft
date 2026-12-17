CC ?= cc
STRIP ?= strip
PREFIX ?= /usr/local
UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)
DIST_OS := $(shell uname -s | tr '[:upper:]' '[:lower:]')
SIZE_LIMIT := 153600

CSTD := $(shell printf 'int x;\n' | $(CC) -std=c23 -x c -fsyntax-only - 2>/dev/null && printf '%s' -std=c23 || printf '%s' -std=c2x)
WARN_FLAGS := $(CSTD) -Wall -Wextra -Werror -Wpedantic -Wshadow -Wconversion -Wdouble-promotion -Wstrict-prototypes -Wmissing-prototypes -Wformat=2 -Wvla
OPT_FLAGS ?= -O2
ARCH_FLAGS ?=
EXTRA_CFLAGS ?=
LDFLAGS ?=
STRIP_BINARY ?= yes

ifeq ($(UNAME_S),Linux)
  LDLIBS := -lpthread
  STRIP_FLAGS := --strip-all -R .comment
  REL_GC_CFLAGS := -flto -ffunction-sections -fdata-sections -fomit-frame-pointer -fno-asynchronous-unwind-tables -fno-unwind-tables -fvisibility=hidden
  REL_GC_LDFLAGS := -flto -Wl,--gc-sections -Wl,-z,max-page-size=4096
  COLD_OPT_FLAGS := -Os
else ifeq ($(UNAME_S),Darwin)
  LDLIBS :=
  STRIP_FLAGS := -x
  REL_GC_CFLAGS := -flto -fomit-frame-pointer -fno-asynchronous-unwind-tables -fno-unwind-tables -fvisibility=hidden
  REL_GC_LDFLAGS := -flto -Wl,-dead_strip
  ifneq ($(filter arm64-%,$(shell $(CC) $(ARCH_FLAGS) -dumpmachine)),)
    REL_GC_LDFLAGS += -Wl,-rename_section,__TEXT,__cstring,__DATA_CONST,__cstring
  endif
  COLD_OPT_FLAGS := -Oz
endif

ifneq ($(strip $(CLEFT_USE_SYS_ZLIB)),)
  EXTRA_CFLAGS += -DCLEFT_USE_SYS_ZLIB
  LDLIBS += -lz
endif

CORE_SRCS := \
  src/util.c \
  src/hash.c \
  src/inflate.c \
  src/config.c \
  src/odb.c \
  src/refs.c \
  src/index.c \
  src/tree.c \
  src/cow_linux.c \
  src/cow_darwin.c \
  src/worktree.c \
  src/dedupe.c \
  src/gc.c

HDRS := $(wildcard src/*.h)
SRCS := $(CORE_SRCS) src/main.c
OBJS := $(SRCS:.c=.o)
CORE_OBJS := $(CORE_SRCS:.c=.o)

TARGET := cleft
UNIT_BIN := tests/test_unit

OBJ_OPT_FLAGS = $(OPT_FLAGS)
GC_CFLAGS :=
GC_LDFLAGS :=
ifeq ($(OPT_FLAGS),-O2)
  $(OBJS) $(SYNC_OBJS) cleft-sync $(TARGET): OBJ_OPT_FLAGS = $(COLD_OPT_FLAGS)
  GC_CFLAGS := $(REL_GC_CFLAGS)
  GC_LDFLAGS := $(REL_GC_LDFLAGS)
endif

CFLAGS = $(WARN_FLAGS) $(OBJ_OPT_FLAGS) $(GC_CFLAGS) $(ARCH_FLAGS) $(EXTRA_CFLAGS)

.PHONY: all clean test test-unit test-parity bench debug asan size install uninstall dist

all: $(TARGET)

SYNC_OBJS := src/sync.o src/switch.o src/status.o src/monitor_$(DIST_OS).o
src/sync.o: CFLAGS += -include src/status.h -Dmain=cleft_fetch_main
cleft-sync: $(SYNC_OBJS) $(CORE_OBJS)
	$(CC) $(CFLAGS) $(GC_LDFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS) $(if $(filter Darwin,$(UNAME_S)),-framework CoreServices)
ifeq ($(STRIP_BINARY),yes)
	$(STRIP) $(STRIP_FLAGS) $@
endif

$(TARGET): $(OBJS) | cleft-sync
	$(CC) $(CFLAGS) $(GC_LDFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)
ifeq ($(STRIP_BINARY),yes)
	$(STRIP) $(STRIP_FLAGS) $@
endif

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

debug:
	$(MAKE) clean
	$(MAKE) STRIP_BINARY=no OPT_FLAGS="-O0 -g" $(TARGET)

asan:
	$(MAKE) clean
	$(MAKE) STRIP_BINARY=no OPT_FLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" LDFLAGS="-fsanitize=address,undefined" $(TARGET) $(UNIT_BIN)

$(UNIT_BIN): tests/test_unit.c $(CORE_OBJS) $(HDRS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_unit.c $(CORE_OBJS) $(LDLIBS)

test-unit: $(UNIT_BIN)
	./$(UNIT_BIN)

test-parity: $(TARGET)
	bash tests/test_parity.sh ./$(TARGET)

test-gc: $(TARGET)
	bash tests/test_gc.sh ./$(TARGET)

test: test-unit test-parity test-gc

bench: $(TARGET)
	python3 bench/bench.py --cleft ./$(TARGET)

size: $(TARGET)
	@for bin in $(TARGET) cleft-sync; do \
	  bytes=$$(wc -c < $$bin); echo "$$bin: $$bytes bytes"; \
	  test "$$bytes" -lt "$(SIZE_LIMIT)" || exit 1; done

install: $(TARGET)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 cleft-sync "$(DESTDIR)$(PREFIX)/bin/cleft-sync"
	install -m 0755 $(TARGET) "$(DESTDIR)$(PREFIX)/bin/$(TARGET)"
ifeq ($(STRIP_BINARY),yes)
	$(STRIP) $(STRIP_FLAGS) "$(DESTDIR)$(PREFIX)/bin/$(TARGET)"
endif
	ln -sf $(TARGET) "$(DESTDIR)$(PREFIX)/bin/git-$(TARGET)"
	install -d "$(DESTDIR)$(PREFIX)/share/man/man1"
	install -m 0644 man/cleft.1 "$(DESTDIR)$(PREFIX)/share/man/man1/cleft.1"
	ln -sf cleft.1 "$(DESTDIR)$(PREFIX)/share/man/man1/git-cleft.1"
	install -d "$(DESTDIR)$(PREFIX)/share/bash-completion/completions"
	install -m 0644 completions/cleft.bash "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/cleft"
	ln -sf cleft "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/git-cleft"
	install -d "$(DESTDIR)$(PREFIX)/share/zsh/site-functions"
	install -m 0644 completions/_cleft "$(DESTDIR)$(PREFIX)/share/zsh/site-functions/_cleft"
	install -d "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d"
	install -m 0644 completions/cleft.fish "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/cleft.fish"
	ln -sf cleft.fish "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/git-cleft.fish"

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/cleft-sync"
	rm -f "$(DESTDIR)$(PREFIX)/bin/$(TARGET)" "$(DESTDIR)$(PREFIX)/bin/git-$(TARGET)"
	rm -f "$(DESTDIR)$(PREFIX)/share/man/man1/cleft.1" "$(DESTDIR)$(PREFIX)/share/man/man1/git-cleft.1"
	rm -f "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/cleft" "$(DESTDIR)$(PREFIX)/share/bash-completion/completions/git-cleft"
	rm -f "$(DESTDIR)$(PREFIX)/share/zsh/site-functions/_cleft"
	rm -f "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/cleft.fish" "$(DESTDIR)$(PREFIX)/share/fish/vendor_completions.d/git-cleft.fish"

dist:
	$(MAKE) clean
	$(MAKE) OPT_FLAGS=-O2 ARCH_FLAGS= EXTRA_CFLAGS= LDFLAGS= CLEFT_USE_SYS_ZLIB= STRIP_BINARY=yes size
	@set -e; \
	version=$$(./$(TARGET) --version); \
	archive=$(TARGET)-$${version#$(TARGET) }-$(DIST_OS)-$(UNAME_M).tar.gz; \
	mkdir -p dist; \
	COPYFILE_DISABLE=1 tar -czf "dist/$$archive" $(TARGET) cleft-sync LICENSE README.md man/cleft.1 completions/; \
	cd dist; \
	if command -v sha256sum >/dev/null 2>&1; then sha256sum "$$archive"; \
	else shasum -a 256 "$$archive"; fi > SHA256SUMS; \
	printf 'Created dist/%s and dist/SHA256SUMS\n' "$$archive"

clean:
	rm -f $(SYNC_OBJS) cleft-sync $(OBJS) $(TARGET) $(UNIT_BIN)
	rm -rf *.dSYM src/*.dSYM tests/test_unit.dSYM dist/
