
#include "project_502/common.h"
#include "project_502/config_loaders.h"
#include "project_502/md5_handler.h"

#include <stdio.h>
#include <dirent.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <pthread.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static ClientThreadConfig tracker_cfg;
static ServerThreadConfig upload_cfg;
static char my_ip[INET_ADDRSTRLEN] = "127.0.0.1";

/* ------------------------------------------------------------------ helpers */

static int send_all(int s, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0)
    {
        ssize_t n = send(s, p, len, 0);
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_full(int s, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0)
    {
        ssize_t n = recv(s, p, len, 0);
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_line(int s, char *buf, size_t size)
{
    size_t i = 0;
    while (i + 1 < size)
    {
        char c;
        if (recv(s, &c, 1, 0) <= 0)
            return -1;
        if (c == '\n')
        {
            buf[i] = '\0';
            return 0;
        }
        buf[i++] = c;
    }
    return -1;
}

static int connect_to(struct in_addr ip, unsigned short port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr = ip;

    struct timeval timeout = {5, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        close(s);
        return -1;
    }
    return s;
}

/* Helper to compute MD5 of a file on disk using compute_md5_hex from md5_handler.c */
static int compute_file_md5_hex(const char *path, char *out_hex)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    rewind(f);
    if (fsize < 0)
    {
        fclose(f);
        return -1;
    }
    unsigned char *buf = malloc((size_t)fsize + 1);
    if (!buf)
    {
        fclose(f);
        return -1;
    }
    size_t n = fread(buf, 1, (size_t)fsize, f);
    fclose(f);
    if (n != (size_t)fsize)
    {
        free(buf);
        return -1;
    }
    int rc = compute_md5_hex(buf, (size_t)fsize, out_hex);
    free(buf);
    return rc;
}

/* Connects to tracker, sends one command, and returns the malloc'd reply */
static char *tracker_request(const char *msg)
{
    int s = connect_to(tracker_cfg.server_ip, tracker_cfg.server_port);
    if (s < 0)
    {
        fprintf(stderr, "Cannot connect to tracker %s:%d\n",
                inet_ntoa(tracker_cfg.server_ip), tracker_cfg.server_port);
        return NULL;
    }

    size_t mlen = strlen(msg);
    if (send_all(s, msg, mlen) < 0 ||
        (mlen > 0 && msg[mlen - 1] != '\n' && send_all(s, "\n", 1) < 0))
    {
        fprintf(stderr, "Failed to send request to tracker\n");
        close(s);
        return NULL;
    }

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf)
    {
        close(s);
        return NULL;
    }
    for (;;)
    {
        if (len + 1024 + 1 > cap)
        {
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp)
            {
                free(buf);
                close(s);
                return NULL;
            }
            buf = tmp;
        }
        ssize_t n = recv(s, buf + len, cap - len - 1, 0);
        if (n <= 0)
            break;
        len += (size_t)n;
    }
    close(s);
    buf[len] = '\0';
    return buf;
}

static void detect_own_ip(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(tracker_cfg.server_port);
    addr.sin_addr = tracker_cfg.server_ip;
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0)
    {
        struct sockaddr_in me;
        socklen_t len = sizeof(me);
        if (getsockname(s, (struct sockaddr *)&me, &len) == 0)
            inet_ntop(AF_INET, &me.sin_addr, my_ip, sizeof(my_ip));
    }
    close(s);
}

/* ------------------------------------------------------------ upload server */

static ssize_t shared_read(const char *, unsigned long long, size_t, void *);

static void *serve_peer(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char line[512];

    while (read_line(fd, line, sizeof(line)) == 0)
    {
        char *msg = line;
        if (*msg == '<')
            msg++;
        size_t n = strlen(msg);
        while (n > 0 && (msg[n - 1] == '>' || msg[n - 1] == '\r' || msg[n - 1] == ' '))
            msg[--n] = '\0';

        char name[256];
        unsigned long long start, size;
        /* Enforce strict 1024-byte chunk limit */
        if (sscanf(msg, "GET %255s %llu %llu", name, &start, &size) != 3 ||
            size == 0 || size > MAX_CHUNK_SIZE)
        {
            send_all(fd, "<GET invalid>\n", 14);
            continue;
        }

        unsigned char data[MAX_CHUNK_SIZE];
        ssize_t got = shared_read(name,start,(size_t)size,data);
        if (got <= 0)
        {
            send_all(fd, "<GET invalid>\n", 14);
            continue;
        }

        char reply[64 + MAX_CHUNK_SIZE];
        int hlen = snprintf(reply, 64, "<GET ok %zd>\n", got);
        memcpy(reply + hlen, data, (size_t)got);
        if (send_all(fd, reply, (size_t)hlen + (size_t)got) < 0)
            break;
    }
    close(fd);
    return NULL;
}

static void *upload_server(void *arg)
{
    int listener = (int)(intptr_t)arg;
    for (;;)
    {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            continue;
        pthread_t tid;
        if (pthread_create(&tid, NULL, serve_peer, (void *)(intptr_t)fd) != 0)
        {
            close(fd);
            continue;
        }
        pthread_detach(tid);
    }
    return NULL;
}

static int start_upload_server(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(upload_cfg.peer_port);

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(s, SOMAXCONN) < 0)
    {
        perror("bind/listen");
        close(s);
        return -1;
    }

    pthread_t tid;
    if (pthread_create(&tid, NULL, upload_server, (void *)(intptr_t)s) != 0)
    {
        close(s);
        return -1;
    }
    pthread_detach(tid);
    return 0;
}

/* ----------------------------------------------------------- commands */

/* Auto-fills file size, MD5, IP, and port from the local shared directory */
static void cmd_createtracker_auto(const char *filename, const char *desc)
{
    char path[600], md5[MD5_HEX_LEN];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", upload_cfg.peer_data_folder, filename);
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
    {
        printf("createtracker: '%s' not found in %s/\n", filename, upload_cfg.peer_data_folder);
        return;
    }
    if (compute_file_md5_hex(path, md5) != 0)
    {
        printf("createtracker: failed to compute MD5 for %s\n", path);
        return;
    }

    char d[256];
    snprintf(d, sizeof(d), "%s", (desc && *desc) ? desc : "shared_file");
    for (char *p = d; *p; p++)
        if (isspace((unsigned char)*p))
            *p = '_';

    char msg[1024];
    snprintf(msg, sizeof(msg), "<createtracker %s %llu %s %s %s %d>\n",
             filename, (unsigned long long)st.st_size, d, md5, my_ip, upload_cfg.peer_port);
    printf("Sending: %s", msg);

    char *reply = tracker_request(msg);
    if (reply)
    {
        printf("%s", reply);
        free(reply);
    }
}

static void cmd_updatetracker_auto(const char *filename, const char *start_s, const char *end_s)
{
    char path[600];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", upload_cfg.peer_data_folder, filename);
    uint64_t start = 0, end = 0;

    if (start_s && end_s)
    {
        start = strtoull(start_s, NULL, 10);
        end = strtoull(end_s, NULL, 10);
    }
    else if (stat(path, &st) == 0)
    {
        end = (uint64_t)st.st_size;
    }

    char msg[1024];
    snprintf(msg, sizeof(msg), "<updatetracker %s %llu %llu %s %d>\n",
             filename, (unsigned long long)start, (unsigned long long)end, my_ip, upload_cfg.peer_port);
    printf("Sending: %s", msg);

    char *reply = tracker_request(msg);
    if (reply)
    {
        printf("%s", reply);
        free(reply);
    }
}

#define SEGMENT_BYTES (64ULL * MAX_CHUNK_SIZE)
#define DOWNLOAD_WORKERS 8
typedef unsigned long long Byte;
typedef struct {
    struct in_addr ip;
    unsigned port;
    Byte first, end;
    long long stamp;
    int failed;
} Source;

typedef struct {
    char name[256], md5[33], data[720], map[730], final[600], cache[610], dir[610];
    Byte size;
    Source *sources;
    size_t count;
} Transfer;

static int valid_name(const char *s)
{
    return *s && *s != '.' && !strchr(s, '/') && !strpbrk(s, " <>\r\n\t");
}

static int metadata(FILE *file, const char *name, Transfer *t, int sources)
{
    char line[2048], stored[256] = "";
    int has_size = 0;
    if (!valid_name(name) || strlen(name) >= sizeof(t->name)) return 0;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "Filename: %255s", stored) == 1) continue;
        if (sscanf(line, "Filesize: %llu", &t->size) == 1) { has_size = 1; continue; }
        if (sscanf(line, "MD5: %32s", t->md5) == 1) continue;
        Source s = {0};
        char ip[16];
        if (sources && sscanf(line, "%15[^:]:%u:%llu:%llu:%lld", ip, &s.port,
                &s.first, &s.end, &s.stamp) == 5 && s.port && s.port <= 65535 &&
                inet_pton(AF_INET, ip, &s.ip) == 1 &&
                (strcmp(ip, my_ip) || s.port != upload_cfg.peer_port)) {
            Source *p = realloc(t->sources, (t->count + 1) * sizeof(s));
            if (!p) return 0;
            t->sources = p;
            p[t->count++] = s;
        }
    }
    if (ferror(file) || !has_size || t->size > INT64_MAX || strcmp(name, stored) ||
        strlen(t->md5) != 32 || strspn(t->md5, "0123456789abcdefABCDEF") != 32) return 0;
    strcpy(t->name, name);
    snprintf(t->final, sizeof(t->final), "%s/%s", upload_cfg.peer_data_folder, name);
    snprintf(t->cache, sizeof(t->cache), "%s.track", t->final);
    snprintf(t->dir, sizeof(t->dir), "%s/.downloads/%s",upload_cfg.peer_data_folder,name);
    snprintf(t->data, sizeof(t->data), "%s/%s-%llu.part",t->dir,t->md5,t->size);
    snprintf(t->map, sizeof(t->map), "%s.map", t->data);
    return 1;
}

static int cached(Transfer *t, const char *name, int sources)
{
    char path[610];
    snprintf(path, sizeof(path), "%s/%s.track", upload_cfg.peer_data_folder, name);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = metadata(f, name, t, sources);
    fclose(f);
    return ok;
}

static int marked(int fd, Byte index)
{
    char flag;
    return pread(fd, &flag, 1, index) == 1 && flag == 1;
}

static ssize_t shared_read(const char *name, Byte start, size_t size, void *buf)
{
    if (!valid_name(name) || start > INT64_MAX - size) return -1;
    Transfer t = {0};
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", upload_cfg.peer_data_folder, name);
    if (cached(&t, name, 0)) {
        if (start >= t.size || size > t.size - start) return -1;
        int map = open(t.map, O_RDONLY);
        int data = open(t.data, O_RDONLY);
        int ready = map >= 0 && data >= 0 && marked(map, start / SEGMENT_BYTES) &&
                    marked(map, (start + size - 1) / SEGMENT_BYTES);
        if (map >= 0) close(map);
        ssize_t n = ready ? pread(data, buf, size, start) : -1;
        if (data >= 0) close(data);
        if (n == (ssize_t)size) return n;
        /* Publication can race an upload: recheck the cache before opening the final file. */
        if (access(t.cache, F_OK) == 0) return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = pread(fd, buf, size, start);
    close(fd);
    return n == (ssize_t)size ? n : -1;
}

static void advertise(const char *name, Byte first, Byte end)
{
    char msg[512], expected[320];
    snprintf(msg, sizeof(msg), "<updatetracker %s %llu %llu %s %u>\n",
             name, first, end, my_ip, upload_cfg.peer_port);
    snprintf(expected, sizeof(expected), "<updatetracker %s succ>\n", name);
    char *reply = tracker_request(msg);
    if (!reply || strcmp(reply, expected))
        fprintf(stderr, "Range update pending for %s [%llu,%llu)\n", name, first, end);
    free(reply);
}

typedef struct {
    Transfer *t;
    Source *src;
    Byte first, end;
    int data, map, status;
} Piece;

static void *fetch_piece(void *arg)
{
    Piece *p = arg;
    Byte at = p->first;
    while (at < p->end) {
        if (at != p->first) {
            Source *next = NULL;
            for (size_t i = 0; i < p->t->count; i++) {
                Source *candidate = &p->t->sources[i];
                if (!candidate->failed && candidate->first <= at && candidate->end > at &&
                    (!next || candidate->stamp > next->stamp)) next = candidate;
            }
            if (!next) return NULL;
            p->src = next;
        }
        Byte limit = p->end < p->src->end ? p->end : p->src->end;
        int s = connect_to(p->src->ip, p->src->port);
        if (s < 0) return NULL;
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &p->src->ip, ip, sizeof(ip));
        printf("Peer %u downloading %s [%llu,%llu) from %s:%u\n",
               upload_cfg.peer_port, p->t->name, at, limit, ip, p->src->port);
        while (at < limit) {
            unsigned len = limit-at < MAX_CHUNK_SIZE ? (unsigned)(limit-at) : MAX_CHUNK_SIZE;
            char req[400], header[64], buf[MAX_CHUNK_SIZE];
            unsigned got;
            snprintf(req, sizeof(req), "<GET %s %llu %u>\n", p->t->name, at, len);
            if (send_all(s, req, strlen(req)) || read_line(s, header, sizeof(header)) ||
                sscanf(header, "<GET ok %u>", &got) != 1 || got != len || read_full(s,buf,len)) {
                close(s);
                return NULL;
            }
            if (pwrite(p->data, buf, len, at) != (ssize_t)len) {
                p->status = -1;
                close(s);
                return NULL;
            }
            at += len;
        }
        close(s);
    }
    /* Publish the availability byte only after the entire segment reached disk. */
    char flag = 1;
    if (fdatasync(p->data) || pwrite(p->map, &flag, 1, p->first / SEGMENT_BYTES) != 1 ||
        fdatasync(p->map)) { p->status = -1; return NULL; }
    p->status = 1;
    advertise(p->t->name, p->first, p->end);
    return NULL;
}

static Source *choose(Transfer *t, Byte first, Byte end, Piece *batch, int used)
{
    Source *best = NULL;
    for (size_t i = 0; i < t->count; i++) {
        Source *s = &t->sources[i];
        if (s->failed || s->first > first || s->end < end) continue;
        int busy = 0;
        for (int j = 0; j < used; j++)
            if (batch[j].src->ip.s_addr == s->ip.s_addr && batch[j].src->port == s->port)
                busy = 1;
        if (!busy && (!best || best->stamp < s->stamp)) best = s;
    }
    return best;
}

/* A peer can offer a range shorter than our local checkpoint size. Start
 * the segment when the available ranges together cover all of its bytes. */
static int covered(Transfer *t, Byte first, Byte end)
{
    while (first < end) {
        Byte next = first;
        for (size_t i = 0; i < t->count; i++) {
            Source *s = &t->sources[i];
            if (!s->failed && s->first <= first && s->end > next) next = s->end;
        }
        if (next == first) return 0;
        first = next;
    }
    return 1;
}

static int migrate_prefix(Transfer *t, int data, int map)
{
    char record[740];
    snprintf(record, sizeof(record), "%s.progress", t->data);
    FILE *f = fopen(record, "r");
    if (!f) return errno == ENOENT;
    Byte count = 0;
    struct stat st;
    int valid = fscanf(f,"%llu",&count)==1 && fstat(data,&st)==0 &&
                count <= (Byte)st.st_size && count <= t->size &&
                (count == t->size || count % SEGMENT_BYTES == 0);
    fclose(f);
    for (Byte at = 0; valid && at < count; at += SEGMENT_BYTES)
        if (pwrite(map,"\1",1,at / SEGMENT_BYTES) != 1) return 0;
    return fdatasync(map) == 0 && unlink(record) == 0;
}

static int refresh_cache(const char *trackname, const char *name);

static void download(Transfer *t)
{
    char actual[33], trackname[264];
    snprintf(trackname, sizeof(trackname), "%s.track", t->name);
    struct stat complete;
    if (stat(t->final, &complete) == 0 && (Byte)complete.st_size == t->size &&
        compute_file_md5_hex(t->final, actual) == 0 && !strcasecmp(actual, t->md5)) {
        unlink(t->cache);
        unlink(t->map);
        unlink(t->data);
        rmdir(t->dir);
        advertise(t->name, 0, t->size);
        return;
    }
    char dir[400];
    snprintf(dir,sizeof(dir),"%s/.downloads",upload_cfg.peer_data_folder);
    if (mkdir(dir,0700) && errno != EEXIST) { perror("download directory"); return; }
    if (mkdir(t->dir,0700) && errno != EEXIST) { perror("file progress directory"); return; }
    /* Import the contiguous-prefix checkpoint from the earlier downloader. */
    char old[720], old_record[740], record[740];
    snprintf(old,sizeof(old),"%s/%s-%llu.part",dir,t->md5,t->size);
    snprintf(old_record,sizeof(old_record),"%s.progress",old);
    snprintf(record,sizeof(record),"%s.progress",t->data);
    if (access(old_record,F_OK)==0) {
        if (access(t->data,F_OK) && rename(old,t->data)) { perror("import partial file"); return; }
        if (rename(old_record,record)) { perror("import progress record"); return; }
    }
    int data = open(t->data,O_RDWR|O_CREAT,0600);
    int map = open(t->map,O_RDWR|O_CREAT,0600);
    if (data < 0 || map < 0 || !migrate_prefix(t,data,map)) goto done;
    struct stat st;
    if (fstat(data,&st) || (st.st_size != (off_t)t->size &&
        (ftruncate(map,(st.st_size / SEGMENT_BYTES)) || ftruncate(data,t->size)))) goto done;
    Byte cursor = 0;
    int interval = tracker_cfg.update_interval > 0 ? tracker_cfg.update_interval : 900;
    time_t refresh_at = time(NULL) + interval;
    while (cursor < t->size) {
        if (time(NULL) >= refresh_at) {
            Transfer latest = {0};
            if (refresh_cache(trackname, t->name) && cached(&latest, t->name, 1)) {
                if (strcasecmp(latest.md5, t->md5) || latest.size != t->size) {
                    free(latest.sources);
                    goto done;
                }
                /* During this attempt, keep trying alternatives to failed endpoints. */
                for (size_t i = 0; i < t->count; i++) {
                    if (!t->sources[i].failed) continue;
                    for (size_t j = 0; j < latest.count; j++)
                        if (latest.sources[j].ip.s_addr == t->sources[i].ip.s_addr &&
                            latest.sources[j].port == t->sources[i].port)
                            latest.sources[j].failed = 1;
                }
                free(t->sources);
                t->sources = latest.sources;
                t->count = latest.count;
            } else free(latest.sources);
            refresh_at = time(NULL) + interval;
        }
        Piece batch[DOWNLOAD_WORKERS];
        pthread_t threads[DOWNLOAD_WORKERS];
        int used = 0;
        while (cursor < t->size && marked(map,cursor / SEGMENT_BYTES)) cursor += SEGMENT_BYTES;
        if (cursor >= t->size) break;
        for (Byte at = cursor; at < t->size && used < DOWNLOAD_WORKERS; at += SEGMENT_BYTES) {
            if (marked(map,at / SEGMENT_BYTES)) continue;
            Byte end = at + SEGMENT_BYTES < t->size ? at + SEGMENT_BYTES : t->size;
            Source *s = choose(t,at,at+1,batch,used);
            if (!s) {
                if ((size_t)used == t->count) break;
                continue;
            }
            if (s->end < end && !covered(t,at,end)) continue;
            batch[used] = (Piece){t,s,at,end,data,map,0};
            used++;
        }
        if (!used) goto done;
        int started = 0;
        while (started < used &&
               !pthread_create(&threads[started],NULL,fetch_piece,&batch[started])) started++;
        if (!started) goto done;
        for (int i = 0; i < started; i++) pthread_join(threads[i],NULL);
        int disk_error = 0;
        for (int i = 0; i < started; i++) {
            if (!batch[i].status) batch[i].src->failed = 1;
            if (batch[i].status < 0) disk_error = 1;
        }
        if (disk_error) { fprintf(stderr,"Could not save segment for %s\n",t->name); goto done; }
    }
    if (compute_file_md5_hex(t->data,actual)) goto done;
    if (strcasecmp(actual,t->md5)) {
        fprintf(stderr,"Checksum mismatch for %s, resetting segment record\n",t->name);
        if (ftruncate(map,0)) perror("reset segment record");
    } else if (rename(t->data,t->final) == 0) {
        unlink(t->cache);
        unlink(t->map);
        rmdir(t->dir);
        advertise(t->name,0,t->size);
        printf("File %s download complete (MD5 verified)\n",t->name);
    } else perror("publish download");
done:
    if (map >= 0) close(map);
    if (data >= 0) close(data);
}

/* Install a verified cache atomically so upload workers always see a whole file. */
static int refresh_cache(const char *trackname, const char *name)
{
    char msg[400], path[610], tmp[620];
    snprintf(msg,sizeof(msg),"<GET %s>\n",trackname);
    char *reply = tracker_request(msg);
    if (!reply) return 0;
    const char begin[] = "<REP GET BEGIN>\n<";
    char *end = strstr(reply,">\n<REP GET END ");
    char digest[33], actual[33];
    int ok = 0;
    if (!strncmp(reply,begin,sizeof(begin)-1) && end && end >= reply+sizeof(begin)-1 &&
        sscanf(end,">\n<REP GET END %32[0123456789abcdefABCDEF]>",digest)==1) {
        char *body = reply+sizeof(begin)-1;
        size_t len = end-body;
        Transfer t = {0};
        FILE *input = fmemopen(body,len,"r");
        if (input) {
            ok = metadata(input,name,&t,0) && !compute_md5_hex((unsigned char*)body,len,actual) &&
                 !strcasecmp(actual,digest);
            fclose(input);
        }
        if (ok) {
            snprintf(path,sizeof(path),"%s/%s",upload_cfg.peer_data_folder,trackname);
            snprintf(tmp,sizeof(tmp),"%s/.tracker-cache.tmp",upload_cfg.peer_data_folder);
            FILE *f = fopen(tmp,"wb");
            ok = 0;
            if (f) {
                ok = fwrite(body,1,len,f)==len && fflush(f)==0 && fsync(fileno(f))==0;
                if (fclose(f)) ok=0;
                if (ok) ok = rename(tmp,path)==0;
                if (!ok) unlink(tmp);
            }
        }
    }
    free(reply);
    return ok;
}

/* Serialize file-level recovery and interactive GET. Segment workers run concurrently. */
static pthread_mutex_t transfer_lock = PTHREAD_MUTEX_INITIALIZER;
static void run_get(const char *trackname)
{
    size_t len = strlen(trackname);
    if (len <= 6 || len-6 >= 256 || strcmp(trackname+len-6,".track") || !valid_name(trackname))
        return;
    char name[256];
    memcpy(name,trackname,len-6);
    name[len-6]=0;
    Transfer t = {0};
    if (!refresh_cache(trackname,name))
        fprintf(stderr,"Could not refresh %s; checking local cache\n",trackname);
    if (cached(&t,name,1)) download(&t);
    free(t.sources);
}

static void cmd_get(const char *trackname)
{
    pthread_mutex_lock(&transfer_lock);
    run_get(trackname);
    pthread_mutex_unlock(&transfer_lock);
}

static int tracker_name(const char *s)
{
    size_t n = strlen(s);
    return n > 6 && !strcmp(s+n-6,".track");
}

static void renew_partial(const char *trackname)
{
    char name[256];
    size_t n = strlen(trackname)-6;
    if (n >= sizeof(name)) return;
    memcpy(name,trackname,n);
    name[n]=0;
    Transfer t = {0};
    if (!cached(&t,name,0)) return;
    int map = open(t.map,O_RDONLY);
    if (map < 0) return;
    Byte at = 0;
    while (at < t.size) {
        if (!marked(map,at/SEGMENT_BYTES)) { at+=SEGMENT_BYTES; continue; }
        Byte first=at;
        do { at+=SEGMENT_BYTES; } while (at<t.size && marked(map,at/SEGMENT_BYTES));
        advertise(name,first,at<t.size?at:t.size);
    }
    close(map);
}

static void *maintenance(void *arg)
{
    int recover = arg != NULL;
    do {
        DIR *dir = opendir(upload_cfg.peer_data_folder);
        if (dir) {
            struct dirent *e;
            while ((e=readdir(dir))) {
                if (!valid_name(e->d_name)) continue;
                if (tracker_name(e->d_name)) {
                    if (recover) {
                        pthread_mutex_lock(&transfer_lock);
                        char path[610];
                        snprintf(path,sizeof(path),"%s/%s",upload_cfg.peer_data_folder,e->d_name);
                        if (!access(path,F_OK)) run_get(e->d_name);
                        pthread_mutex_unlock(&transfer_lock);
                    } else renew_partial(e->d_name);
                } else if (!recover) {
                    char path[610], pending[620];
                    snprintf(path,sizeof(path),"%s/%s",upload_cfg.peer_data_folder,e->d_name);
                    snprintf(pending,sizeof(pending),"%s.track",path);
                    struct stat st;
                    if (access(pending,F_OK) && !stat(path,&st) && S_ISREG(st.st_mode))
                        advertise(e->d_name,0,st.st_size);
                }
            }
            closedir(dir);
        }
        sleep(tracker_cfg.update_interval > 0 ? tracker_cfg.update_interval : 900);
    } while (1);
    return NULL;
}


/* ------------------------------------------------------------------------ main */

static void print_help(void)
{
    printf("\nMidterm Demo Commands:\n"
           "  REQ LIST  (or 'list')                              - request list of tracker files\n"
           "  GET <file>.track                                   - get tracker file & download file\n"
           "  createtracker <file> [desc]                        - auto-create tracker from %s/\n"
           "  createtracker <file> <size> <desc> <md5> <ip> <pt> - manual 6-arg createtracker\n"
           "  updatetracker <file> [start end]                   - auto-update tracker entry\n"
           "  updatetracker <file> <start> <end> <ip> <port>     - manual 5-arg updatetracker\n"
           "  <...>                                              - send raw bracketed command\n"
           "  quit\n\n",
           upload_cfg.peer_data_folder);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    if (!client_thread_config_loader("clientThreadConfig.cfg", &tracker_cfg) ||
        !server_thread_config_loader("serverThreadConfig.cfg", &upload_cfg))
    {
        fprintf(stderr, "Error loading config files.\n");
        return 1;
    }

    mkdir(upload_cfg.peer_data_folder, 0755);
    detect_own_ip();

    if (start_upload_server() != 0)
        return 1;

    printf("Peer listening on %s:%d | Tracker at %s:%d | Shared dir: %s/\n",
           my_ip, upload_cfg.peer_port,
           inet_ntoa(tracker_cfg.server_ip), tracker_cfg.server_port,
           upload_cfg.peer_data_folder);
    pthread_t renew, recover;
    if (pthread_create(&renew,NULL,maintenance,NULL) ||
        pthread_create(&recover,NULL,maintenance,&tracker_cfg)) {
        fprintf(stderr, "Could not start maintenance threads\n");
        return 1;
    }
    pthread_detach(renew);
    pthread_detach(recover);
    print_help();

    char line[1024];
    while (printf("peer> "), fflush(stdout), fgets(line, sizeof(line), stdin) != NULL)
    {
        line[strcspn(line, "\r\n")] = '\0';
        char *cmd = line;
        while (isspace((unsigned char)*cmd))
            cmd++;
        if (*cmd == '\0')
            continue;

        /* 1. Raw bracketed protocol command: <REQ LIST>, <createtracker ...>, etc. */
        if (*cmd == '<')
        {
            char *reply = tracker_request(cmd);
            if (reply)
            {
                printf("%s", reply);
                free(reply);
            }
            continue;
        }

        /* 2. Exact match for "REQ LIST" or "list" */
        if (strcasecmp(cmd, "REQ LIST") == 0 || strcasecmp(cmd, "list") == 0)
        {
            char *reply = tracker_request("<REQ LIST>\n");
            if (reply)
            {
                printf("%s", reply);
                free(reply);
            }
            continue;
        }

        /* Tokenize arguments for GET, createtracker, updatetracker */
        char copy[1024];
        snprintf(copy, sizeof(copy), "%s", cmd);
        char *tok[8] = {0};
        int ntok = 0;
        char *save = NULL;
        for (char *t = strtok_r(copy, " \t", &save); t && ntok < 8; t = strtok_r(NULL, " \t", &save))
            tok[ntok++] = t;

        if (strcasecmp(tok[0], "get") == 0 && ntok >= 2)
        {
            cmd_get(tok[1]);
        }
        else if (strcasecmp(tok[0], "createtracker") == 0)
        {
            if (ntok == 7) /* Manual 6-arg format from rubric */
            {
                char msg[sizeof(line) + 3];
                snprintf(msg, sizeof(msg), "<%s>\n", cmd);
                char *reply = tracker_request(msg);
                if (reply)
                {
                    printf("%s", reply);
                    free(reply);
                }
            }
            else if (ntok >= 2) /* Auto-fill from local file */
            {
                cmd_createtracker_auto(tok[1], ntok >= 3 ? tok[2] : "shared_file");
            }
            else
                printf("Usage: createtracker <filename> [description]\n");
        }
        else if (strcasecmp(tok[0], "updatetracker") == 0)
        {
            if (ntok == 6) /* Manual 5-arg format from rubric */
            {
                char msg[sizeof(line) + 3];
                snprintf(msg, sizeof(msg), "<%s>\n", cmd);
                char *reply = tracker_request(msg);
                if (reply)
                {
                    printf("%s", reply);
                    free(reply);
                }
            }
            else if (ntok >= 2) /* Auto-fill IP and port */
            {
                cmd_updatetracker_auto(tok[1], ntok >= 4 ? tok[2] : NULL, ntok >= 4 ? tok[3] : NULL);
            }
            else
                printf("Usage: updatetracker <filename> [start_byte end_byte]\n");
        }
        else if (strcasecmp(tok[0], "help") == 0)
        {
            print_help();
        }
        else if (strcasecmp(tok[0], "quit") == 0 || strcasecmp(tok[0], "exit") == 0)
        {
            break;
        }
        else
        {
            printf("Unknown command. Type 'help'.\n");
        }
    }
    return 0;
}