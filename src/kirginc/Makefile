ifeq ($(origin CC),default)
CC := musl-gcc
endif
CFLAGS  := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -Os -ffunction-sections -fdata-sections -I../../include -fno-pie
LDFLAGS := -fno-pie -no-pie -static -Wl,--gc-sections -Wl,--build-id=none
BIN     := kirginc
UICC    := gcc
UIPKGS  := x11 xext cairo freetype2 harfbuzz fontconfig
UIBIN   := kirginc-ui

all: $(BIN)

$(BIN): main.c ../../include/display_list_v1.h ../../include/kirginc_ipc_v1.h
	$(CC) $(CFLAGS) main.c -o $@ $(LDFLAGS)
	strip $@

ui: $(UIBIN)

$(UIBIN): x11_shell.c asset_store.h ../../include/display_list_v1.h ../../include/kirginc_ipc_v1.h ../../include/kirginc_memfd_v1.h
	$(UICC) -std=c11 -Wall -Wextra -Werror -Os -I../../include $$(pkg-config --cflags $(UIPKGS)) x11_shell.c -o $@ $$(pkg-config --libs $(UIPKGS))

clean:
	rm -f $(BIN) $(UIBIN)
