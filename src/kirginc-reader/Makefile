# Fiziksel alt sınır kolu (varsayılan: musl statik, non-PIE)
ifeq ($(origin CC),default)
CC          := musl-gcc
endif
CFLAGS_BASE := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -Os -flto \
               -ffunction-sections -fdata-sections -I../../include
LDFLAGS_MIN := -fno-pie -no-pie -static -Wl,--gc-sections -Wl,--build-id=none

SRCS := main.c html_parser.c http_client.c kr_inflate.c tui.c ipc_client.c export.c
BIN  := kirginc-reader

# WITH_BEARSSL=1 make ile derlemek için src/kirginc-reader/ca_anchors.h gerekir
ifeq ($(WITH_BEARSSL),1)
BEARSSL_DIR ?= ../../third_party/bearssl
CFLAGS_BASE += -DKR_WITH_BEARSSL -I$(BEARSSL_DIR)/inc
LDFLAGS_MIN += -L$(BEARSSL_DIR)/build
LDLIBS      += -lbearssl
endif

.PHONY: all glibc-dyn audit clean

all: $(BIN)

EXTRA_DEPS :=
ifeq ($(WITH_BEARSSL),1)
EXTRA_DEPS += ca_anchors.h
endif

ca_anchors.h: gen_ca_anchors.py
	python3 gen_ca_anchors.py /etc/ssl/certs/ca-certificates.crt ca_anchors.h

$(BIN): $(SRCS) arena.h charset.h html_parser.h http_client.h kr_inflate.h tui.h ipc_client.h export.h $(EXTRA_DEPS)
	$(CC) $(CFLAGS_BASE) -fno-pie $(SRCS) -o $(BIN) $(LDFLAGS_MIN) $(LDLIBS)
	strip $(BIN)

# Karşılaştırma için dinamik Debian glibc kolu
glibc-dyn: $(SRCS)
	gcc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -Os -I../../include \
	    $(SRCS) -o $(BIN)-glibc $(LDLIBS)
	strip $(BIN)-glibc

audit: $(BIN)
	size -A $(BIN)
	@echo "--- .data.rel.ro / .rela.dyn / PT_LOAD kontrolu ---"
	readelf -S $(BIN) | grep -E 'Name|\.text|\.rodata|\.data\.rel\.ro|\.rela\.dyn|\.data|\.bss' || true
	readelf -l $(BIN) | grep -A1 LOAD || true

clean:
	rm -f $(BIN) $(BIN)-glibc
