CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
PKG_CONFIG ?= pkg-config
INCLUDES = -I/usr/local/include $(shell $(PKG_CONFIG) --cflags xft 2>/dev/null)
LIBS = -L/usr/local/lib $(shell $(PKG_CONFIG) --libs xft x11 2>/dev/null || echo "-lX11 -lXft")

ft: ft.c
	$(CC) $(CFLAGS) $(INCLUDES) ft.c -o ft $(LIBS)

strip: ft
	strip ft

clean:
	rm -f ft tinytext

.PHONY: strip clean
