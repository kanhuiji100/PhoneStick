CC ?= cc
CFLAGS ?= -O2
CFLAGS += -std=c11 -Wall -Wextra -Werror

SOURCES = main.c functionfs.c media.c scsi.c sparse_copy.c udf_reclaim.c util.c
HEADERS = $(wildcard *.h)
ANDROID_ASSET = ../../app/src/main/assets/pscdrw

.PHONY: all android test
all: pscdrw

pscdrw: $(SOURCES) $(HEADERS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -pthread -o $@ $(SOURCES)

# Point ANDROID_CC at the NDK's aarch64-linux-android24-clang.
android:
	@test -n "$(ANDROID_CC)" || { echo 'Set ANDROID_CC to the NDK arm64 compiler' >&2; exit 1; }
	"$(ANDROID_CC)" $(CPPFLAGS) $(CFLAGS) -static -Wl,--strip-all $(LDFLAGS) -pthread -o $(ANDROID_ASSET) $(SOURCES)

test:
	@set -e; tmp=$$(mktemp -d); \
	trap 'test -n "$$tmp" && rm -f -- "$$tmp/test_media" "$$tmp/test_scsi" && rmdir -- "$$tmp"' EXIT; \
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I. -o "$$tmp/test_media" tests/test_media.c media.c util.c; \
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -I. -o "$$tmp/test_scsi" tests/test_scsi.c scsi.c util.c; \
	"$$tmp/test_media"; \
	"$$tmp/test_scsi"; \
	python3 tests/test_udf_reclaim.py
