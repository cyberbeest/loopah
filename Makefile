CFLAGS ?= -O2 -Wall -Wextra
all: loopah
loopah: main.c engine.c mixer.c recorder.c analyze.c clipio.c cliptable.c engine.h mixer.h recorder.h analyze.h clipio.h cliptable.h
	$(CC) $(CFLAGS) -o $@ main.c engine.c mixer.c recorder.c analyze.c clipio.c cliptable.c $$(pkg-config --cflags --libs gtk+-3.0 libpulse alsa libopusenc opusfile) -lm -lpthread
analyze: analyze.c analyze_cli.c analyze.h clipio.h
	$(CC) $(CFLAGS) -o $@ analyze.c analyze_cli.c $$(pkg-config --cflags --libs opusfile) -lm
clean:
	rm -f loopah analyze
