CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11
LDFLAGS ?=

SRC = j2534_slcan.c
DEF = j2534_slcan.def

.PHONY: all x86 x64 clean

all: x64

x64:
	$(CC) $(CFLAGS) -shared -DWIN32 -D_WINDOWS -o j2534_slcan_x64.dll $(SRC) $(DEF) $(LDFLAGS) -Wl,--kill-at

x86:
	$(CC) $(CFLAGS) -m32 -shared -DWIN32 -D_WINDOWS -o j2534_slcan_x86.dll $(SRC) $(DEF) $(LDFLAGS) -Wl,--kill-at

clean:
	del /Q j2534_slcan_x86.dll j2534_slcan_x64.dll *.o *.obj *.exp *.lib 2>NUL || exit 0
