CFLAGS ?= -O2 -Wall -Wextra
PKGS = gtk+-3.0 libpulse alsa libopusenc opusfile
SRC = main.c app.c settings.c audioctl.c session.c tracks.c wave.c \
      engine.c mixer.c recorder.c analyze.c clipio.c cliptable.c clipstore.c sessionlog.c minijson.c

all: loopah

loopah: $(SRC) $(wildcard *.h)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(shell pkg-config --cflags --libs $(PKGS)) -lm -lpthread

analyze: analyze.c analyze_cli.c analyze.h
	$(CC) $(CFLAGS) -o $@ analyze.c analyze_cli.c $(shell pkg-config --cflags --libs opusfile) -lm

# Tests: small programs in tests/, each prints one line and fails the build when a check fails.
TESTS = tests/test_engine_rounds tests/test_sessionlog tests/test_recorder tests/test_analyze tests/test_clipstore

tests/test_engine_rounds: tests/test_engine_rounds.c engine.c recorder.c $(wildcard *.h tests/test.h)
	$(CC) $(CFLAGS) -o $@ tests/test_engine_rounds.c engine.c recorder.c $(shell pkg-config --cflags --libs libpulse opusfile libopusenc) -lm -lpthread

tests/test_sessionlog: tests/test_sessionlog.c sessionlog.c minijson.c tests/test.h
	$(CC) $(CFLAGS) -o $@ tests/test_sessionlog.c sessionlog.c minijson.c $(shell pkg-config --cflags --libs glib-2.0)

tests/test_recorder: tests/test_recorder.c recorder.c tests/test.h
	$(CC) $(CFLAGS) -o $@ tests/test_recorder.c recorder.c $(shell pkg-config --cflags --libs glib-2.0 libopusenc) -lm -lpthread

tests/test_analyze: tests/test_analyze.c analyze.c tests/test.h
	$(CC) $(CFLAGS) -o $@ tests/test_analyze.c analyze.c $(shell pkg-config --cflags --libs glib-2.0 opusfile libopusenc) -lm

tests/test_clipstore: tests/test_clipstore.c clipstore.c analyze.c tests/test.h
	$(CC) $(CFLAGS) -o $@ tests/test_clipstore.c clipstore.c analyze.c $(shell pkg-config --cflags --libs glib-2.0 opusfile libopusenc) -lm

test: $(TESTS)
	@for t in $(TESTS); do ./$$t || exit 1; done; echo "all tests passed"

clean:
	rm -f loopah analyze $(TESTS)
