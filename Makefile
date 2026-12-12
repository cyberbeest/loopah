CFLAGS ?= -O2 -Wall -Wextra
all: loopah
loopah: main.c engine.c mixer.c recorder.c engine.h mixer.h recorder.h
	$(CC) $(CFLAGS) -o $@ main.c engine.c mixer.c recorder.c $$(pkg-config --cflags --libs gtk+-3.0 libpulse alsa libopusenc) -lm -lpthread
clean:
	rm -f loopah
