all: peer tracker

# the same peer program is built into three folders to simulate three peers
peer: peer.c
	mkdir -p peer1 peer2 peer3
	gcc peer.c -o ./peer1/peer -lcrypto -pthread
	gcc peer.c -o ./peer2/peer -lcrypto -pthread
	gcc peer.c -o ./peer3/peer -lcrypto -pthread

tracker: tracker.c
	gcc tracker.c -o ./TrackerFolder/tracker -lcrypto -pthread

clean:
	rm -f peer1/peer peer2/peer peer3/peer TrackerFolder/tracker
