# On macOS, Homebrew's OpenSSL is not on the compiler's default search path.
# Elsewhere (e.g. Linux) this stays empty and the system OpenSSL is used.
OPENSSL_PREFIX := $(shell brew --prefix openssl@3 2>/dev/null)
ifneq ($(OPENSSL_PREFIX),)
SSL_FLAGS := -I$(OPENSSL_PREFIX)/include -L$(OPENSSL_PREFIX)/lib
endif

all: peer tracker

# the same peer program is built into three folders to simulate three peers
peer: peer.c
	mkdir -p peer1 peer2 peer3
	gcc $(SSL_FLAGS) peer.c -o ./peer1/peer -lcrypto -pthread
	gcc $(SSL_FLAGS) peer.c -o ./peer2/peer -lcrypto -pthread
	gcc $(SSL_FLAGS) peer.c -o ./peer3/peer -lcrypto -pthread

tracker: tracker.c
	gcc $(SSL_FLAGS) tracker.c -o ./TrackerFolder/tracker -lcrypto -pthread

clean:
	rm -f peer1/peer peer2/peer peer3/peer TrackerFolder/tracker
