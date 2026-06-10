CC = clang
CFLAGS = -O2 -Wall -Wextra
LDFLAGS = -framework IOKit

fans: fans.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

install: fans
	sudo ./fans install

uninstall:
	sudo fans uninstall

clean:
	rm -f fans

.PHONY: install uninstall clean
