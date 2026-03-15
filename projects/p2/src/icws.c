/*
 * icws.c — IC Web Server, Milestone 2
 *
 * Concurrent HTTP/1.1 server using a pre-spawned thread pool.
 * Supports persistent (keep-alive) connections, poll()-based timeouts,
 * and protects the non-thread-safe lex/yacc parser with a mutex.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <getopt.h>
#include <pthread.h>
#include <poll.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>

#include "parse.h"
#include "queue.h"
#include "threadpool.h"

#define BACKLOG        128
#define RECV_BUF_SIZE  8192    /* reject headers larger than this   */
#define SEND_BUF_SIZE  65536   /* file-copy chunk size              */

struct ServerConfig {
    int   listen_port;
    char *www_root;
    int   num_threads;
    int   timeout_sec;  
};

static volatile int      running = 1;
static pthread_mutex_t   parse_mutex = PTHREAD_MUTEX_INITIALIZER;

static void sig_handler(int sig) {
    (void)sig;
    running = 0;
}

static ssize_t write_all(int fd, const void *buf, size_t n) {
    const char *p   = buf;
    size_t      left = n;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p    += w;
        left -= w;
    }
    return (ssize_t)n;
}

static void http_date(char *buf, size_t len) {
    time_t     now = time(NULL);
    struct tm *tm  = gmtime(&now);
    strftime(buf, len, "%a, %d %b %Y %H:%M:%S GMT", tm);
}

static const char *mime_type(const char *path) {
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    if (strcasecmp(ext, ".html") == 0 || strcasecmp(ext, ".htm") == 0)
        return "text/html";
    if (strcasecmp(ext, ".css")  == 0) return "text/css";
    if (strcasecmp(ext, ".js")   == 0) return "text/javascript";
    if (strcasecmp(ext, ".txt")  == 0) return "text/plain";
    if (strcasecmp(ext, ".jpg")  == 0 || strcasecmp(ext, ".jpeg") == 0)
        return "image/jpeg";
    if (strcasecmp(ext, ".png")  == 0) return "image/png";
    if (strcasecmp(ext, ".gif")  == 0) return "image/gif";
    return "application/octet-stream";
}

static void send_error(int fd, int code, const char *reason) {
    char date[64];
    http_date(date, sizeof(date));

    char body[256];
    int  blen = snprintf(body, sizeof(body),
        "<html><body><h1>%d %s</h1></body></html>\r\n", code, reason);

    char hdr[512];
    int  hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Date: %s\r\n"
        "Server: icws/1.0\r\n"
        "Connection: close\r\n"
        "Content-Type: text/html\r\n"
        "Content-Length: %d\r\n"
        "\r\n",
        code, reason, date, blen);

    write_all(fd, hdr,  hlen);
    write_all(fd, body, blen);
}

static const char *find_header(const Request *req, const char *name) {
    for (int i = 0; i < req->header_count; i++)
        if (strcasecmp(req->headers[i].header_name, name) == 0)
            return req->headers[i].header_value;
    return NULL;
}

static int resolve_path(const char *www_root, const char *uri,
                        char *filepath, size_t filepath_sz) {
    if (uri[strlen(uri) - 1] == '/')
        snprintf(filepath, filepath_sz, "%s%sindex.html", www_root, uri);
    else
        snprintf(filepath, filepath_sz, "%s%s", www_root, uri);

    char resolved[4096];
    if (realpath(filepath, resolved) == NULL)
        return -1;

    char root_resolved[4096];
    if (realpath(www_root, root_resolved) == NULL)
        return -1;

    if (strncmp(resolved, root_resolved, strlen(root_resolved)) != 0)
        return -1;

    strncpy(filepath, resolved, filepath_sz - 1);
    filepath[filepath_sz - 1] = '\0';
    return 0;
}

static int poll_read_ready(int fd, int timeout_ms) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret < 0) {
        if (errno == EINTR) return 0;  
        return -1;
    }
    if (ret == 0) return 0;            
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
    return 1;
}

static int handle_one_request(int conn_fd,
                               const struct ServerConfig *cfg,
                               char *leftover, int *leftover_len) {
    int timeout_ms = cfg->timeout_sec * 1000;

    char buf[RECV_BUF_SIZE + 1];
    int  total = 0;
    int  found = 0;

    if (*leftover_len > 0) {
        memcpy(buf, leftover, *leftover_len);
        total         = *leftover_len;
        *leftover_len = 0;
        if (memmem(buf, total, "\r\n\r\n", 4)) found = 1;
    }

    while (!found && total < RECV_BUF_SIZE) {
        int ready = poll_read_ready(conn_fd, timeout_ms);
        if (ready == 0) {
            send_error(conn_fd, 408, "Request Timeout");
            return 0;
        }
        if (ready < 0) return 0;

        ssize_t n = read(conn_fd, buf + total, RECV_BUF_SIZE - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;   

        total += (int)n;

        if (memmem(buf, total, "\r\n\r\n", 4)) { found = 1; break; }
    }

    if (!found) {
        send_error(conn_fd, 400, "Bad Request");
        return 0;
    }

    char *hdr_end = memmem(buf, total, "\r\n\r\n", 4);
    int   hdr_len = (int)(hdr_end - buf) + 4;

    int excess = total - hdr_len;
    if (excess > 0) {
        memcpy(leftover, buf + hdr_len, excess);
        *leftover_len = excess;
    }

    buf[hdr_len] = '\0';

    pthread_mutex_lock(&parse_mutex);
    Request *req = parse(buf, hdr_len, conn_fd);
    pthread_mutex_unlock(&parse_mutex);

    if (!req) {
        send_error(conn_fd, 400, "Bad Request");
        return 0;
    }

    int http11 = (strcmp(req->http_version, "HTTP/1.1") == 0);
    int http10 = (strcmp(req->http_version, "HTTP/1.0") == 0);
    if (!http11 && !http10) {
        send_error(conn_fd, 505, "HTTP Version Not Supported");
        free(req->headers); free(req);
        return 0;
    }

    int keep_alive = http11;   /* HTTP/1.1 defaults to keep-alive */
    const char *conn_hdr = find_header(req, "Connection");
    if (conn_hdr) {
        if (strcasecmp(conn_hdr, "close")      == 0) keep_alive = 0;
        if (strcasecmp(conn_hdr, "keep-alive") == 0) keep_alive = 1;
    }

    int is_head = (strcmp(req->http_method, "HEAD") == 0);
    int is_get  = (strcmp(req->http_method, "GET")  == 0);

    if (!is_get && !is_head) {
        send_error(conn_fd, 501, "Not Implemented");
        free(req->headers); free(req);
        return keep_alive;
    }

    char filepath[4096];
    if (resolve_path(cfg->www_root, req->http_uri,
                     filepath, sizeof(filepath)) < 0) {
        send_error(conn_fd, 404, "Not Found");
        free(req->headers); free(req);
        return keep_alive;
    }

    struct stat st;
    if (stat(filepath, &st) < 0 || !S_ISREG(st.st_mode)) {
        send_error(conn_fd, 404, "Not Found");
        free(req->headers); free(req);
        return keep_alive;
    }

    char date[64], last_mod[64];
    http_date(date, sizeof(date));

    struct tm *lm = gmtime(&st.st_mtime);
    strftime(last_mod, sizeof(last_mod), "%a, %d %b %Y %H:%M:%S GMT", lm);

    char hdr[1024];
    int  hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Date: %s\r\n"
        "Server: icws/1.0\r\n"
        "Connection: %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %ld\r\n"
        "Last-Modified: %s\r\n"
        "\r\n",
        date,
        keep_alive ? "keep-alive" : "close",
        mime_type(filepath),
        (long)st.st_size,
        last_mod);

    if (write_all(conn_fd, hdr, hlen) < 0) {
        free(req->headers); free(req);
        return 0;
    }

    if (is_get) {
        int file_fd = open(filepath, O_RDONLY);
        if (file_fd >= 0) {
            char fbuf[SEND_BUF_SIZE];
            ssize_t nr;
            while ((nr = read(file_fd, fbuf, sizeof(fbuf))) > 0) {
                if (write_all(conn_fd, fbuf, (size_t)nr) < 0) break;
            }
            close(file_fd);
        }
    }

    free(req->headers);
    free(req);
    return keep_alive;
}

static void handle_connection(int conn_fd, const struct ServerConfig *cfg) {
    char leftover[RECV_BUF_SIZE];
    int  leftover_len = 0;

    while (handle_one_request(conn_fd, cfg, leftover, &leftover_len))
        ;
}

static void *worker_thread(void *arg) {
    ThreadPool *pool = (ThreadPool *)arg;

    while (1) {
        Job job;
        if (queue_pop(&pool->queue, &job) < 0)
            break;

        handle_connection(job.conn_fd, pool->config);
        close(job.conn_fd);
    }
    return NULL;
}

void threadpool_init(ThreadPool *pool, int num_threads,
                     ServerConfig *config) {
    pool->num_threads = num_threads;
    pool->config      = config;
    pool->threads     = malloc(sizeof(pthread_t) * num_threads);
    queue_init(&pool->queue);

    for (int i = 0; i < num_threads; i++)
        pthread_create(&pool->threads[i], NULL, worker_thread, pool);
}

int threadpool_submit(ThreadPool *pool, Job job) {
    return queue_push(&pool->queue, job);
}

void threadpool_destroy(ThreadPool *pool) {
    queue_shutdown(&pool->queue);
    for (int i = 0; i < pool->num_threads; i++)
        pthread_join(pool->threads[i], NULL);
    queue_destroy(&pool->queue);
    free(pool->threads);
}

int main(int argc, char *argv[]) {

    struct sigaction sa = { .sa_handler = sig_handler };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    static struct option long_opts[] = {
        { "port",       required_argument, 0, 'p' },
        { "root",       required_argument, 0, 'r' },
        { "numThreads", required_argument, 0, 'n' },
        { "timeout",    required_argument, 0, 't' },
        { 0, 0, 0, 0 }
    };

    ServerConfig cfg = {
        .listen_port = -1,
        .www_root    = NULL,
        .num_threads = 4,
        .timeout_sec = 5
    };

    int opt, idx;
    while ((opt = getopt_long(argc, argv, "p:r:n:t:", long_opts, &idx)) != -1) {
        switch (opt) {
            case 'p': cfg.listen_port = atoi(optarg); break;
            case 'r': cfg.www_root    = optarg;       break;
            case 'n': cfg.num_threads = atoi(optarg); break;
            case 't': cfg.timeout_sec = atoi(optarg); break;
            default:
                fprintf(stderr,
                    "Usage: %s --port <port> --root <root> "
                    "--numThreads <n> --timeout <sec>\n", argv[0]);
                return 1;
        }
    }

    if (cfg.listen_port < 1 || !cfg.www_root) {
        fprintf(stderr,
            "Usage: %s --port <port> --root <root> "
            "--numThreads <n> --timeout <sec>\n", argv[0]);
        return 1;
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }

    int yes = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(cfg.listen_port),
        .sin_addr.s_addr = INADDR_ANY
    };
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(listen_fd, BACKLOG) < 0) {
        perror("listen"); return 1;
    }

    ThreadPool pool;
    threadpool_init(&pool, cfg.num_threads, &cfg);

    printf("icws listening on port %d, root=%s, threads=%d, timeout=%ds\n",
           cfg.listen_port, cfg.www_root,
           cfg.num_threads, cfg.timeout_sec);

    while (running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int conn_fd = accept(listen_fd,
                             (struct sockaddr *)&client_addr, &client_len);
        if (conn_fd < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }

        Job job;
        job.conn_fd = conn_fd;
        inet_ntop(AF_INET, &client_addr.sin_addr,
                  job.remote_addr, sizeof(job.remote_addr));

        if (threadpool_submit(&pool, job) < 0) {
            fprintf(stderr, "threadpool_submit: out of memory\n");
            close(conn_fd);
        }
    }

    close(listen_fd);
    threadpool_destroy(&pool);
    printf("icws shutting down.\n");
    return 0;
}