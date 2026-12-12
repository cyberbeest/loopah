CFLAGS ?= -O2 -Wall -Wextra
all: loopah
loopah: main.c engine.c engine.h
	$(CC) $(CFLAGS) -o $@ main.c engine.c $$(pkg-config --cflags --libs gtk+-3.0 libpulse) -lm
clean:
	rm -f loopah
