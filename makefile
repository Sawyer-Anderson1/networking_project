CC := gcc
CFLAGS := -Wall -Iinclude -pthread
LDFLAGS := -pthread
LDLIBS := -lcrypto

# Automatically detect Homebrew OpenSSL on macOS
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    OPENSSL_PREFIX := $(shell brew --prefix openssl 2>/dev/null)
    ifneq ($(OPENSSL_PREFIX),)
        CFLAGS += -I$(OPENSSL_PREFIX)/include
        LDFLAGS += -L$(OPENSSL_PREFIX)/lib
    endif
endif

COMMON_SRCS := src/config_loaders.c src/md5_handler.c
TRACKER_SRCS := src/tracker/tracker.c src/tracker/tracker_commands.c $(COMMON_SRCS)
PEER_SRCS := src/peer/peer.c $(COMMON_SRCS)

PEER_DIRS := peer1 peer2 peer3
PEER_BINS := $(addsuffix /peer,$(PEER_DIRS))

.PHONY: all peers clean

all: tracker peer peers

tracker: $(TRACKER_SRCS)
	$(CC) $(CFLAGS) $(TRACKER_SRCS) -o $@ $(LDFLAGS) $(LDLIBS)

peer: $(PEER_SRCS)
	$(CC) $(CFLAGS) $(PEER_SRCS) -o $@ $(LDFLAGS) $(LDLIBS)

peers: $(PEER_BINS)

$(PEER_BINS): $(PEER_SRCS)
	mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(PEER_SRCS) -o $@ $(LDFLAGS) $(LDLIBS)

clean:
	rm -f tracker peer $(PEER_BINS) *.o src/*.o src/tracker/*.o src/peer/*.o
