PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
VERSION ?= 1.0.0

PS5_CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
PS5_INCDIR := $(PS5_PAYLOAD_SDK)/target/include
PS5_LIBDIR := $(PS5_PAYLOAD_SDK)/target/lib

CFLAGS := -O2 -Wall -D_BSD_SOURCE -std=gnu11 -DGARLIC_VERSION=\"$(VERSION)\" -Isrc -Ithird_party/bearssl/inc -I$(PS5_INCDIR)
SQLITE_FLAGS := -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_WAL -w
LDFLAGS := -L$(PS5_LIBDIR)
LIBS := third_party/bearssl/build/libbearssl.a -lkernel_sys -lkernel -lSceSystemService -lSceUserService -lSceFsInternalForVsh -lSceRegMgr -lSceNet
CMP_SRCS := $(wildcard src/CMP/*.c)
HUB_SRCS := src/main.c src/savehub_ext.c src/http_fetch.c src/pc_convert.c

all: garlic-savehub.elf dist/homebrew/GarlicSaveHub/eboot.elf

.DELETE_ON_ERROR:

third_party/bearssl/build/libbearssl.a:
	$(MAKE) -C third_party/bearssl CC="$(PS5_CC)" AR="$(PS5_PAYLOAD_SDK)/bin/prospero-ar" LD="$(PS5_CC)" CFLAGS="-O2 -fPIC" build/libbearssl.a

src/ui.h: src/ui.html
	xxd -i -n src_ui_html src/ui.html > $@

src/sqlite3.o: src/sqlite3.c
	$(PS5_CC) -O2 -D_BSD_SOURCE -std=gnu11 -I$(PS5_INCDIR) $(SQLITE_FLAGS) -c -o $@ $<

src/miniz_tinfl.o: src/miniz_tinfl.c
	$(PS5_CC) -O2 -D_BSD_SOURCE -std=gnu11 -Isrc -I$(PS5_INCDIR) -w -c -o $@ $<

garlic-savehub.elf: $(HUB_SRCS) src/savehub_ext.h src/http_fetch.h src/pc_convert.h src/sfo_account.h src/ui.h src/sqlite3.o src/miniz_tinfl.o $(CMP_SRCS) third_party/bearssl/build/libbearssl.a
	$(PS5_CC) $(CFLAGS) $(LDFLAGS) -o $@ $(HUB_SRCS) src/miniz_tinfl.o src/sqlite3.o $(CMP_SRCS) $(LIBS)

dist/homebrew/GarlicSaveHub/eboot.elf: garlic-savehub.elf
	mkdir -p dist/homebrew/GarlicSaveHub/sce_sys
	cp -f garlic-savehub.elf $@

clean:
	rm -f garlic-savehub.elf dist/homebrew/GarlicSaveHub/eboot.elf src/ui.h src/sqlite3.o src/miniz_tinfl.o

.PHONY: all clean
