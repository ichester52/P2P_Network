#include <sys/stat.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/file.h>
#include <sys/time.h>
#include <openssl/evp.h>

// Configuration variables to replace the previus hardcoded #define values
char tracker_ip[50];
int tracker_port;
int update_interval;

// Server configuration variables
int server_listen_port;
char shared_folder[100];

#define MAXLINE 200
#define CHUNK_SIZE 1024    // largest chunk one request may ask for (the serving peer enforces it)
#define SEGMENT_SIZE 16384 // the file is downloaded in segments of this size, chosen sequentially
#define MAX_THREADS 4      // most segments (each from a different peer) downloaded at the same time
#define MAX_PEERS 64       // most peer lines read from one tracker file
#define CACHE_DIR "cache"  // local tracker cache: the tracker file of every incomplete download

// this peer's own IP address, taken from its connection to the tracker
char my_ip[INET_ADDRSTRLEN] = "127.0.0.1";

// one peer line of a tracker file: ip:port:start:end:timestamp
struct peer_entry
{
	char ip[64];
	int port;
	long start, end, timestamp;
};

// one segment of a download, fetched by its own thread
struct segment_job
{
	char filename[200];
	char ip[64];
	int port;
	int peer;   // index into the peer list
	long start, end;
	char *data; // the downloaded bytes
	int ok;     // 1 when every byte arrived
};

void *serve_peer(void *arg);
void *refresh_thread(void *arg);
int download_file(const char *filename);
int fetch_tracker(int sockid, const char *filename);

/** Loads the server configuration files. Reads serverThreadConfig.cfg to get peer's listening port
 */

void load_server_config(const char *filename)
{
	// create the file and open it for reading
	FILE *file = fopen(filename, "r");
	if (file == NULL)
	{
		printf("Error: Could not open client config file: %s\n", filename);
		exit(1);
	}

	char buffer[100];

	// Line 1: Peer listening port
	if (fgets(buffer, sizeof(buffer), file) != NULL)
	{
		server_listen_port = atoi(buffer);
	}

	// Line 2: Shared folder name (stripping newline)
	if (fgets(buffer, sizeof(buffer), file) != NULL)
	{
		buffer[strcspn(buffer, "\r\n")] = 0;
		strcpy(shared_folder, buffer);
	}

	printf("Server config loaded successfully (Listening Port: %d, Shared Folder: %s)\n",
		   server_listen_port, shared_folder);

	// close file
	fclose(file);
}

/** Loads the clent configuration files. Reads clientThreadConfig.cfg to get tracker server details
 *  and the periodic updatetracker interval.
 */

void load_client_config(const char *filename)
{
	// create the file and open it for reading
	FILE *file = fopen(filename, "r");
	if (file == NULL)
	{
		printf("Error: Could not open client config file: %s\n", filename);
		exit(1);
	}

	char buffer[100];

	// Line 1: Tracker Server Port (3490)
	if (fgets(buffer, sizeof(buffer), file) != NULL)
	{
		tracker_port = atoi(buffer);
	}

	// Line 2: Tracker Server IP Address (127.0.0.1)
	if (fgets(buffer, sizeof(buffer), file) != NULL)
	{
		buffer[strcspn(buffer, "\r\n")] = 0;
		strcpy(tracker_ip, buffer);
	}

	// Line 3: Periodic updatetracker interval (900)
	if (fgets(buffer, sizeof(buffer), file) != NULL)
	{
		update_interval = atoi(buffer);
	}

	// close file
	fclose(file);
}

// function to start the peer's listening server

void start_peer_server(int port)
{
	int server_fd, new_socket;
	struct sockaddr_in address;
	int opt = 1;
	int addrlen = sizeof(address);

	// create socket file descriptor
	if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
	{
		perror("Peer server socket failed");
		exit(EXIT_FAILURE);
	}

	// attach socket to the port in the config files
	if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)))
	{
		perror("setsockopt failed");
		exit(EXIT_FAILURE);
	}

	address.sin_family = AF_INET;
	address.sin_addr.s_addr = INADDR_ANY; // listen on any network interface
	address.sin_port = htons(port);		  // uses the server_listen_port

	// bind socket to the port
	if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0)
	{
		perror("Peer server bind failed");
		exit(EXIT_FAILURE);
	}

	// listen for incoming connections from other peers
	if (listen(server_fd, 3) < 0)
	{
		perror("Peer server listen failed");
		exit(EXIT_FAILURE);
	}

	printf("Peer server is successfully listening on port %d...\n", port);

	// accept part
	while (1)
	{
		// accept() pauses execution until another peer connects to the port
		if ((new_socket = accept(server_fd, (struct sockaddr *)&address, (socklen_t *)&addrlen)) < 0)
		{
			perror("Server accept failed");
			continue; // Keep trying even if one connection fails
		}

		// Each connecting peer is served by its own thread, which reads its chunk
		// requests and sends the chunks from the shared folder (see serve_peer)
		int *arg = malloc(sizeof(int));
		pthread_t tid;
		if (arg == NULL)
		{
			close(new_socket);
			continue;
		}
		*arg = new_socket;
		if (pthread_create(&tid, NULL, serve_peer, arg) != 0)
		{
			perror("Cannot create peer thread");
			close(new_socket);
			free(arg);
			continue;
		}
		pthread_detach(tid); // the thread closes the connection when the peer is done
	}
}

/* ---------------- helpers ---------------- */

// MD5 of a file as 32 hex characters (same function as in tracker.c). Returns 1 on success.
int calculate_md5(const char *path, char *md5_text)
{
	FILE *fp = fopen(path, "rb");
	if (fp == NULL)
	{
		return 0;
	}
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	if (ctx == NULL || EVP_DigestInit_ex(ctx, EVP_md5(), NULL) != 1)
	{
		EVP_MD_CTX_free(ctx);
		fclose(fp);
		return 0;
	}
	unsigned char buffer[65536];
	size_t bytes_read;
	while ((bytes_read = fread(buffer, 1, sizeof(buffer), fp)) > 0)
	{
		EVP_DigestUpdate(ctx, buffer, bytes_read);
	}
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int digest_length = 0;
	int ok = !ferror(fp) && EVP_DigestFinal_ex(ctx, digest, &digest_length) == 1;
	for (unsigned int i = 0; ok && i < digest_length; i++)
	{
		snprintf(md5_text + i * 2, 3, "%02x", (unsigned int)digest[i]);
	}
	EVP_MD_CTX_free(ctx);
	fclose(fp);
	return ok;
}

// size of a regular file, or -1 if it does not exist
long file_size(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
	{
		return -1;
	}
	return (long)st.st_size;
}

// write all bytes (write() may send only part of them)
int write_all(int fd, const char *buf, size_t len)
{
	while (len > 0)
	{
		ssize_t n = write(fd, buf, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		buf += n;
		len -= n;
	}
	return 0;
}

// read exactly len bytes
int read_full(int fd, char *buf, size_t len)
{
	while (len > 0)
	{
		ssize_t n = read(fd, buf, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		buf += n;
		len -= n;
	}
	return 0;
}

// read one line ending in '\n' (the '\n' is dropped). Returns -1 if the connection closed first.
int read_line(int fd, char *buf, int max)
{
	int len = 0;
	while (len < max - 1)
	{
		char c;
		ssize_t n = read(fd, &c, 1);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return len > 0 ? len : -1;
		if (c == '\n')
			break;
		buf[len++] = c;
	}
	buf[len] = '\0';
	return len;
}

// time out instead of hanging on a dead peer, and send small messages immediately
void set_socket_options(int fd)
{
	struct timeval tv = {5, 0};
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)); // also limits connect() on Linux
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

// connect to ip:port, returns the socket or -1
int connect_to(const char *ip, int port)
{
	struct sockaddr_in addr;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	set_socket_options(fd);
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = inet_addr(ip);
	if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0)
	{
		close(fd);
		return -1;
	}
	return fd;
}

// our own IP address is the local address of a connection to the tracker
void remember_my_ip(int sockid)
{
	struct sockaddr_in local;
	socklen_t len = sizeof(local);
	if (getsockname(sockid, (struct sockaddr *)&local, &len) == 0)
	{
		inet_ntop(AF_INET, &local.sin_addr, my_ip, sizeof(my_ip));
	}
}

// connect to the tracker (used by the refresh thread and downloads)
int tracker_connect(void)
{
	int sockid = connect_to(tracker_ip, tracker_port);
	if (sockid >= 0)
	{
		remember_my_ip(sockid);
	}
	return sockid;
}

// tell the tracker we have bytes start..end of a file. Returns 1 on succ.
int send_update(const char *filename, long start, long end)
{
	int sockid = tracker_connect();
	if (sockid < 0)
	{
		return 0;
	}
	char request[MAXLINE], reply[MAXLINE];
	snprintf(request, sizeof(request), "<updatetracker %s %ld %ld %s %d>\n",
		filename, start, end, my_ip, server_listen_port);
	int ok = write_all(sockid, request, strlen(request)) == 0 &&
		read_line(sockid, reply, sizeof(reply)) > 0 && strstr(reply, "succ") != NULL;
	close(sockid);
	return ok;
}

/* ---------------- tracker files ---------------- */

// Sends GET filename.track on an open tracker connection, checks the MD5 sent with it
// and saves the tracker file into the local cache. Returns 1 on success.
int fetch_tracker(int sockid, const char *filename)
{
	char request[MAXLINE];
	snprintf(request, sizeof(request), "<GET %s.track >\n", filename);
	if (write_all(sockid, request, strlen(request)) < 0)
	{
		printf("Failed to write the get request to server\n");
		close(sockid);
		return 0;
	}

	// read the whole reply; the tracker closes the connection when it is done
	static char reply[65536];
	size_t len = 0;
	ssize_t n;
	while (len < sizeof(reply) - 1 && (n = read(sockid, reply + len, sizeof(reply) - 1 - len)) > 0)
	{
		len += n;
	}
	reply[len] = '\0';
	close(sockid);

	char *begin = strstr(reply, "<REP GET BEGIN>\n");
	char *end = strstr(reply, "<REP GET END ");
	if (begin == NULL || end == NULL || end < begin)
	{
		printf("Tracker has no tracker file for %s\n", filename);
		return 0;
	}
	begin += strlen("<REP GET BEGIN>\n");
	char sent_md5[64] = "";
	sscanf(end + strlen("<REP GET END "), "%32[0-9a-fA-F]", sent_md5);

	// save to a temporary file and compare its MD5 with the one the tracker sent
	char path[300], tmp_path[310], md5[33] = "";
	snprintf(path, sizeof(path), "%s/%s.track", CACHE_DIR, filename);
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
	FILE *fp = fopen(tmp_path, "wb");
	if (fp == NULL)
	{
		printf("Cannot write %s\n", tmp_path);
		return 0;
	}
	size_t tracker_len = end - begin;
	int written = fwrite(begin, 1, tracker_len, fp) == tracker_len;
	if (fclose(fp) != 0 || !written)
	{
		printf("Cannot write %s\n", tmp_path);
		remove(tmp_path);
		return 0;
	}
	if (!calculate_md5(tmp_path, md5) || strcasecmp(md5, sent_md5) != 0)
	{
		printf("MD5 of tracker file %s.track does not match, discarding it\n", filename);
		remove(tmp_path);
		return 0;
	}
	remove(tmp_path);

	// overwrite the cached copy in place (keeps a download's lock on it valid)
	fp = fopen(path, "wb");
	if (fp == NULL)
	{
		printf("Cannot write %s\n", path);
		return 0;
	}
	written = fwrite(begin, 1, tracker_len, fp) == tracker_len;
	if (fclose(fp) != 0 || !written)
	{
		printf("Cannot write %s\n", path);
		return 0;
	}
	printf("Tracker file %s.track received, MD5 verified, saved to %s/\n", filename, CACHE_DIR);
	return 1;
}

// Reads the file size, MD5 and peer list of a cached tracker file. Returns 1 on success.
int read_tracker_file(const char *path, long *filesize, char *md5, struct peer_entry *peers, int *npeers)
{
	FILE *fp = fopen(path, "r");
	if (fp == NULL)
	{
		return 0;
	}
	char line[512];
	*filesize = -1;
	*npeers = 0;
	md5[0] = '\0';
	while (fgets(line, sizeof(line), fp) != NULL)
	{
		struct peer_entry *p = &peers[*npeers];
		if (line[0] == '#')
			continue; // comment
		else if (sscanf(line, "Filesize: %ld", filesize) == 1)
			continue;
		else if (sscanf(line, "MD5: %63s", md5) == 1)
			continue;
		else if (*npeers < MAX_PEERS &&
			 sscanf(line, " %63[^:]:%d:%ld:%ld:%ld", p->ip, &p->port, &p->start, &p->end, &p->timestamp) == 5)
			(*npeers)++;
	}
	fclose(fp);
	return *filesize >= 0;
}

/* ---------------- downloading ---------------- */

// Pick the peer with the newest timestamp that has all of bytes start..end and is not
// ourselves, has not failed, and is not already used in this round. Returns its index or -1.
int choose_peer(struct peer_entry *peers, int npeers, long start, long end, int *failed, int *used)
{
	int best = -1;
	for (int i = 0; i < npeers; i++)
	{
		int is_me = peers[i].port == server_listen_port &&
			    (strcmp(peers[i].ip, my_ip) == 0 || strncmp(peers[i].ip, "127.", 4) == 0);
		if (is_me || failed[i] || used[i] || peers[i].start > start || peers[i].end < end)
			continue;
		if (best < 0 || peers[i].timestamp > peers[best].timestamp)
			best = i;
	}
	return best;
}

// Segment thread: download bytes start..end from one peer, in chunks of at most 1024 bytes.
void *segment_worker(void *arg)
{
	struct segment_job *job = arg;
	job->ok = 0;
	int fd = connect_to(job->ip, job->port);
	if (fd < 0)
	{
		printf("Cannot connect to peer %s:%d\n", job->ip, job->port);
		return NULL;
	}
	for (long off = job->start; off < job->end; off += CHUNK_SIZE)
	{
		long size = job->end - off < CHUNK_SIZE ? job->end - off : CHUNK_SIZE;
		char request[MAXLINE * 2], header[MAXLINE * 2];
		long got_start, got_size;
		snprintf(request, sizeof(request), "<GET %s %ld %ld>\n", job->filename, off, size);
		if (write_all(fd, request, strlen(request)) < 0 || read_line(fd, header, sizeof(header)) < 0 ||
		    sscanf(header, "<REP GET %*s %ld %ld>", &got_start, &got_size) != 2 ||
		    got_start != off || got_size != size ||
		    read_full(fd, job->data + (off - job->start), size) < 0)
		{
			printf("Peer %s:%d could not send bytes %ld-%ld of %s\n", job->ip, job->port, off, off + size, job->filename);
			close(fd);
			return NULL;
		}
	}
	close(fd);
	job->ok = 1;
	return NULL;
}

// Downloads the rest of a file using its tracker file in the cache. The downloaded part is
// always the start of the file, so the download continues from the current file size.
// Returns 1 when the file is complete and its MD5 matches.
int download_file(const char *filename)
{
	char cache_path[300], path[300], md5[64];
	struct peer_entry peers[MAX_PEERS];
	int npeers;
	long filesize;
	snprintf(cache_path, sizeof(cache_path), "%s/%s.track", CACHE_DIR, filename);
	snprintf(path, sizeof(path), "%s/%s", shared_folder, filename);

	if (!read_tracker_file(cache_path, &filesize, md5, peers, &npeers))
	{
		printf("Cannot read tracker file %s\n", cache_path);
		return 0;
	}

	// only one download of the same file at a time (another ./peer may be running)
	int lock_fd = open(cache_path, O_RDONLY);
	if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0)
	{
		printf("%s is already being downloaded\n", filename);
		if (lock_fd >= 0)
			close(lock_fd);
		return 0;
	}

	long done = file_size(path);
	if (done < 0 || done > filesize)
	{
		remove(path);
		done = 0;
	}
	if (done > 0 && done < filesize)
	{
		printf("Resuming %s at byte %ld of %ld\n", filename, done, filesize);
	}
	FILE *out = fopen(path, "ab");
	if (out == NULL)
	{
		printf("Cannot open %s\n", path);
		close(lock_fd);
		return 0;
	}

	int failed[MAX_PEERS] = {0};
	char last_peers[512] = "";
	long last_percent = filesize > 0 ? done * 100 / filesize : 100;
	while (done < filesize)
	{
		// choose the next segments in order, each from a different peer
		struct segment_job jobs[MAX_THREADS];
		pthread_t threads[MAX_THREADS];
		int used[MAX_PEERS] = {0};
		int njobs = 0;
		char peer_list[512] = "";
		for (long start = done; njobs < MAX_THREADS && start < filesize; start += SEGMENT_SIZE)
		{
			long end = start + SEGMENT_SIZE < filesize ? start + SEGMENT_SIZE : filesize;
			int p = choose_peer(peers, npeers, start, end, failed, used);
			if (p < 0)
				break;
			used[p] = 1;
			struct segment_job *job = &jobs[njobs];
			snprintf(job->filename, sizeof(job->filename), "%s", filename);
			snprintf(job->ip, sizeof(job->ip), "%s", peers[p].ip);
			job->port = peers[p].port;
			job->peer = p;
			job->start = start;
			job->end = end;
			job->ok = 0;
			job->data = malloc(end - start);
			if (job->data == NULL)
				break;
			char item[100];
			snprintf(item, sizeof(item), "%s%s:%d", njobs ? ", " : "", job->ip, job->port);
			strncat(peer_list, item, sizeof(peer_list) - strlen(peer_list) - 1);
			njobs++;
		}
		if (njobs == 0)
		{
			printf("No peer can send %s from byte %ld right now; will try again at the next refresh\n", filename, done);
			break;
		}
		if (strcmp(peer_list, last_peers) != 0) // only print when the set of peers changes
		{
			printf("File %s requested from %s\n", filename, peer_list);
			strcpy(last_peers, peer_list);
		}

		// download the segments in parallel, one thread per peer
		int started[MAX_THREADS] = {0};
		for (int i = 0; i < njobs; i++)
		{
			started[i] = pthread_create(&threads[i], NULL, segment_worker, &jobs[i]) == 0;
			if (!started[i])
				printf("Cannot create a download thread\n"); // that segment counts as failed
		}
		for (int i = 0; i < njobs; i++)
			if (started[i])
				pthread_join(threads[i], NULL);

		// merge: append finished segments in order and stop at the first one that failed
		int gap = 0, write_error = 0;
		for (int i = 0; i < njobs; i++)
		{
			if (!jobs[i].ok)
			{
				failed[jobs[i].peer] = 1; // do not use this peer again for this download
				gap = 1;
			}
			if (!gap)
			{
				size_t len = jobs[i].end - jobs[i].start;
				if (fwrite(jobs[i].data, 1, len, out) != len || fflush(out) != 0)
				{
					printf("Cannot write to %s (disk full?); stopping the download\n", path);
					write_error = gap = 1;
				}
				else
				{
					done = jobs[i].end;
					send_update(filename, 0, done); // tell the tracker we now have bytes 0..done
				}
			}
			free(jobs[i].data);
		}
		if (write_error)
			break;

		long percent = filesize > 0 ? done * 100 / filesize : 100;
		if (percent / 10 != last_percent / 10 && done < filesize)
		{
			printf("%s: %ld of %ld bytes (%ld%%)\n", filename, done, filesize, percent);
		}
		last_percent = percent;
	}
	fclose(out);

	int complete = 0;
	if (done == filesize)
	{
		char got_md5[33] = "";
		if (calculate_md5(path, got_md5) && strcasecmp(got_md5, md5) == 0)
		{
			remove(cache_path); // download finished: delete the cached tracker file
			send_update(filename, 0, filesize);
			printf("File %s download complete (%ld bytes, MD5 verified)\n", filename, filesize);
			complete = 1;
		}
		else
		{
			printf("MD5 of %s does not match the tracker file; deleting it to download again\n", filename);
			remove(path);
		}
	}
	close(lock_fd);
	return complete;
}

/* ---------------- serving other peers ---------------- */

pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
time_t last_serve_log = 0;

// Thread for one connected peer: answers <GET filename start size> requests until the peer
// closes the connection. Chunks larger than 1024 bytes are refused with <GET invalid>.
void *serve_peer(void *arg)
{
	int fd = *(int *)arg;
	free(arg);
	set_socket_options(fd);

	struct sockaddr_in addr;
	socklen_t addr_len = sizeof(addr);
	char peer_ip[INET_ADDRSTRLEN] = "?";
	if (getpeername(fd, (struct sockaddr *)&addr, &addr_len) == 0)
		inet_ntop(AF_INET, &addr.sin_addr, peer_ip, sizeof(peer_ip));

	char line[MAXLINE * 2], filename[200] = "";
	while (read_line(fd, line, sizeof(line)) >= 0)
	{
		long start, size;
		char data[CHUNK_SIZE];
		char path[300];
		if (sscanf(line, "<GET %199s %ld %ld>", filename, &start, &size) != 3 ||
		    strchr(filename, '/') != NULL || start < 0 || size <= 0 || size > CHUNK_SIZE)
		{
			write_all(fd, "<GET invalid>\n", 14);
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s", shared_folder, filename);
		FILE *fp = fopen(path, "rb");
		int ok = fp != NULL && fseek(fp, start, SEEK_SET) == 0 && fread(data, 1, size, fp) == (size_t)size;
		if (fp != NULL)
			fclose(fp);
		if (!ok) // we do not have these bytes
		{
			write_all(fd, "<GET invalid>\n", 14);
			continue;
		}
		// header and data in one write
		char reply[CHUNK_SIZE + MAXLINE * 2];
		int header_len = snprintf(reply, MAXLINE * 2, "<REP GET %s %ld %ld>\n", filename, start, size);
		memcpy(reply + header_len, data, size);
		if (write_all(fd, reply, header_len + size) < 0)
			break;
	}

	// a download opens a connection per segment, so print at most one line every 5 seconds
	pthread_mutex_lock(&log_lock);
	if (filename[0] != '\0' && time(NULL) - last_serve_log >= 5)
	{
		last_serve_log = time(NULL);
		printf("Sending %s to peer %s\n", filename, peer_ip);
	}
	pthread_mutex_unlock(&log_lock);
	close(fd);
	return NULL;
}

/* ---------------- periodic tracker refresh ---------------- */

// Every update_interval seconds: send updatetracker for every complete shared file, and for
// every incomplete download get the newest tracker file and continue downloading.
void *refresh_thread(void *arg)
{
	(void)arg;
	while (1)
	{
		DIR *dir;
		struct dirent *entry;
		char path[300], cache_path[300];

		// complete files: in the shared folder with no tracker file left in the cache
		if ((dir = opendir(shared_folder)) != NULL)
		{
			while ((entry = readdir(dir)) != NULL)
			{
				snprintf(path, sizeof(path), "%s/%s", shared_folder, entry->d_name);
				snprintf(cache_path, sizeof(cache_path), "%s/%s.track", CACHE_DIR, entry->d_name);
				long size = file_size(path);
				if (entry->d_name[0] != '.' && size >= 0 && file_size(cache_path) < 0)
					send_update(entry->d_name, 0, size);
			}
			closedir(dir);
		}

		// incomplete downloads: every tracker file still in the cache
		if ((dir = opendir(CACHE_DIR)) != NULL)
		{
			while ((entry = readdir(dir)) != NULL)
			{
				char filename[200];
				size_t len = strlen(entry->d_name);
				if (len <= 6 || len >= sizeof(filename) + 6 || strcmp(entry->d_name + len - 6, ".track") != 0)
					continue;
				snprintf(filename, sizeof(filename), "%.*s", (int)(len - 6), entry->d_name);
				snprintf(path, sizeof(path), "%s/%s", shared_folder, filename);
				long have = file_size(path);
				if (have > 0)
					send_update(filename, 0, have); // share the part we already have
				printf("Incomplete download found: %s\n", filename);
				int sockid = tracker_connect();
				if (sockid >= 0)
					fetch_tracker(sockid, filename); // newest peer list (else the cached one is used)
				download_file(filename);
			}
			closedir(dir);
		}
		sleep(update_interval);
	}
	return NULL;
}

int main(int argc, char *argv[])
{
	signal(SIGPIPE, SIG_IGN); // a peer closing its connection early must not kill this program

	// Our own address; filled in from the tracker connection below (my_ip)
	const char *peer_ip = my_ip;

	// Load the configuration files (client and server)
	load_client_config("clientThreadConfig.cfg");
	load_server_config("serverThreadConfig.cfg");
	mkdir(shared_folder, 0755); // shared files and downloads
	mkdir(CACHE_DIR, 0755);     // tracker files of incomplete downloads

	// also accept the manual-testing forms from the project description:
	// REQ LIST, GET <file>.track, createtracker ..., updatetracker ... (any letter case)
	if (argc > 2 && strcasecmp(argv[1], "REQ") == 0 && strcasecmp(argv[2], "LIST") == 0)
		argv[1] = "list";
	else if (argc > 1 && (strcasecmp(argv[1], "list") == 0 || strcasecmp(argv[1], "get") == 0 ||
			      strcasecmp(argv[1], "create") == 0 || strcasecmp(argv[1], "update") == 0))
		for (char *c = argv[1]; *c; c++)
			*c = (*c >= 'A' && *c <= 'Z') ? *c + 32 : *c; // to lower case

	// "./peer" or "./peer server" runs the peer: serve other peers, refresh the tracker
	// periodically and finish incomplete downloads
	if (argc < 2 || strcasecmp(argv[1], "server") == 0)
	{
		pthread_t refresh_tid;
		if (pthread_create(&refresh_tid, NULL, refresh_thread, NULL) != 0)
		{
			printf("Cannot start the refresh thread\n");
			return 1;
		}
		// This will launch the infinite accept() loop using the port from serverThreadConfig.cfg
		start_peer_server(server_listen_port);
		return 0;
	}

	struct sockaddr_in server_addr;
	int sockid;

	if ((sockid = socket(AF_INET, SOCK_STREAM, 0)) == -1)
	{ // create socket
		printf("socket cannot be created\n");
		exit(0);
	}

	server_addr.sin_family = AF_INET;					 // host byte order
	server_addr.sin_port = htons(tracker_port);			 // convert to network byte order - value from config file
	server_addr.sin_addr.s_addr = inet_addr(tracker_ip); // value from config file
	memset(&(server_addr.sin_zero), '\0', 8);			 // pad the rest of the struct with zeros

	if (connect(sockid, (struct sockaddr *)&server_addr, sizeof(struct sockaddr)) == -1)
	{ // connect and error check. connect should auto assing a port number for the client to
		printf("Cannot connect to server\n");
		exit(0);
	}

	/* If connected successfully*/
	printf("Socket Connected Successfully\n");
	remember_my_ip(sockid);

	if(!strcmp(argv[1],"list")){// if this is LIST command
		printf("list request\n");
		char* list_req= "<REQ LIST>\n";
		if((write(sockid,list_req,strlen(list_req))) < 0){ // Send text without the null terminator.
			printf("Send_request  failure\n"); exit(0);
		}
		printf("List request written to server\n");

		char msg[MAXLINE];
		ssize_t list_response_length;
		while ((list_response_length = read(sockid, msg, sizeof(msg) - 1)) > 0)
		{
			msg[list_response_length] = '\0';
			printf("%s", msg);
		}

        if(list_response_length < 0){// read what server has said
			printf("Read  failure\n"); exit(0); 
		}

		
		close(sockid);
		printf("Connection closed\n");
	    exit(0);
	}

	else if (!strcmp(argv[1], "create"))
	{
		// ./peer create <filename> [description]: the file must be in the shared folder
		if (argc < 3)
		{
			printf("Usage: ./peer create <filename> [description]\n"); exit(0);
		}
		char path[300], md5[33];
		snprintf(path, sizeof(path), "%s/%s", shared_folder, argv[2]);
		long filesize = file_size(path);
		if (filesize < 0 || !calculate_md5(path, md5))
		{
			printf("%s is not a file in %s/\n", argv[2], shared_folder); exit(0);
		}
		const char *description = argc > 3 ? argv[3] : "No_description";
		printf("Create Tracker Message Sending...\n");
		char create_req[512];
		snprintf(create_req, sizeof(create_req),
			"<createtracker %s %ld %s %s %s %d>\n",
			argv[2], filesize, description, md5, peer_ip, server_listen_port);
		if (write(sockid, create_req, strlen(create_req)) < 0)
		{
			printf("Send_request failure\n"); exit(0);
		}

		printf("Create Request Succefully Sent\n");

		char msg[MAXLINE];

		int response_length = read(sockid, msg, sizeof(msg) - 1);

		if (response_length < 0)
		{
			printf("Read Failure\n"); exit(0);
		}

		msg[response_length] = '\0';

		printf("Response: %s\n", msg);

		close(sockid);
		printf("Connection Closed\n");
		exit(0);
	}
	else if (!strcmp(argv[1], "get"))
	{
		// ./peer get <filename>: get the tracker file, check its MD5, save it in the
		// cache, then download the file from the peers listed in it
		if (argc < 3)
		{
			printf("Usage: ./peer get <filename>\n"); exit(0);
		}
		char filename[200];
		snprintf(filename, sizeof(filename), "%s", argv[2]);
		size_t len = strlen(filename);
		if (len > 6 && !strcmp(filename + len - 6, ".track"))
		{
			filename[len - 6] = '\0'; // accept "movie.avi.track" as well as "movie.avi"
		}

		if (fetch_tracker(sockid, filename)) // closes the connection
		{
			download_file(filename);
		}
		exit(0);

	}

	else if (!strcmp(argv[1], "update"))
	{
		// ./peer update <filename> <start_byte> <end_byte>
		if (argc < 5)
		{
			printf("Usage: ./peer update <filename> <start_byte> <end_byte>\n"); exit(0);
		}
		char update_example[300];
		snprintf(update_example, sizeof(update_example),
			"<updatetracker %s %s %s %s %d>\n",
			argv[2], argv[3], argv[4], peer_ip, server_listen_port);

		if (write(sockid, update_example, strlen(update_example)) < 0)
		{
			printf("update request failed\n");
			exit(0);
		}
		
		printf("Update Request sent Succefully\n");

		char read_response[MAXLINE];

		int bytes_read = read(sockid, read_response, sizeof(read_response) -1);

		if (bytes_read < 0)
		{
			perror("Read Failure\n");
		}
		else
		{
			read_response[bytes_read] = '\0';
			printf("Tracker response: %s", read_response);
		}

		close(sockid);
		printf("Connection Closed\n");
	}
	else if ((!strcasecmp(argv[1], "createtracker") && argc == 8) || (!strcasecmp(argv[1], "updatetracker") && argc == 7))
	{
		// raw protocol message typed by hand, sent to the tracker exactly as given:
		//   createtracker filename filesize description md5 ip-address port-number
		//   updatetracker filename start_bytes end_bytes ip-address port-number
		char request[MAXLINE * 2] = "<";
		for (int i = 1; i < argc; i++)
		{
			strncat(request, argv[i], sizeof(request) - strlen(request) - 3);
			strncat(request, i < argc - 1 ? " " : ">\n", sizeof(request) - strlen(request) - 1);
		}
		char response[MAXLINE];
		int n;
		if (write_all(sockid, request, strlen(request)) < 0 || (n = read(sockid, response, sizeof(response) - 1)) < 0)
		{
			printf("Request failed\n"); exit(0);
		}
		response[n] = '\0';
		printf("Tracker response: %s", response);
		close(sockid);
	}
	else
	{
		printf("Usage: ./peer [server] | list | REQ LIST | create <file> [description] | get <file> | GET <file>.track\n"
		       "       | update <file> <start> <end> | createtracker <file> <size> <description> <md5> <ip> <port>\n"
		       "       | updatetracker <file> <start> <end> <ip> <port>\n");
	}

	// comment more later
	
}
