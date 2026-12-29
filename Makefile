PREFIX ?= /usr/local
CC ?= cc
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -D_GNU_SOURCE -Wall -Wextra -fstack-protector-strong -fPIE -D_FORTIFY_SOURCE=3 -pthread $(shell pkg-config --cflags openssl)
LDFLAGS += -pie -Wl,-z,relro,-z,now -pthread
LDLIBS += $(shell pkg-config --libs openssl) -lm
SRC = util.c config.c vault.c net.c imap.c maildir.c smtp.c mime.c html.c pgp.c view.c compose.c worker.c ui.c
SCREEN = screen/target/release/libscreen.a
SAN = -fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g -U_FORTIFY_SOURCE

epistle: main.c $(SRC) epistle.h screen.h $(SCREEN)
	$(CC) $(CFLAGS) -o $@ main.c $(SRC) $(SCREEN) $(LDFLAGS) $(LDLIBS)

epistle-san: main.c $(SRC) epistle.h screen.h $(SCREEN)
	$(CC) $(CFLAGS) $(SAN) -o $@ main.c $(SRC) $(SCREEN) $(LDFLAGS) $(LDLIBS)

$(SCREEN): screen/src/lib.rs screen/Cargo.toml screen/Cargo.lock
	cargo build --release --locked --manifest-path screen/Cargo.toml

test/unit: test/unit.c $(SRC) epistle.h screen.h $(SCREEN)
	$(CC) $(CFLAGS) $(SAN) -I. -o $@ test/unit.c $(SRC) $(SCREEN) $(LDFLAGS) $(LDLIBS)

check: test/unit
	cd test && ASAN_OPTIONS=detect_leaks=0 ./unit

install: epistle
	install -Dm755 epistle $(DESTDIR)$(PREFIX)/bin/epistle

clean:
	rm -f epistle epistle-san test/unit
	rm -rf screen/target

.PHONY: check install clean
