/*
 * icws.c  —  IC Web Server, Milestone 1
 * Sequential HTTP/1.1 server for static GET/HEAD requests.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <getopt.h>

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sendfile.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>

#include "parse.h"

/* ── tunables ────────────────────────────────────────────────────────── */
#define BACKLOG       128
#define RECV_BUF_SIZE 8192   /* max header size we accept          */
#define SEND_BUF_SIZE 65536  /* file-copy buffer                   */

/* ── globals set by signal handler ──────────────────────────────────── */
static volatile int running = 1;

static void sig_handler(int sig) {
    (void)sig;
    running = 0;
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/* Write exactly n bytes, retrying on EINTR / short write */
static ssize_t write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    size_t left = n;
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

/* RFC-1123 date string into buf (must be ≥ 30 bytes) */
static void http_date(char *buf, size_t len) {
    time_t now = time(NULL);
    struct tm *tm = gmtime(&now);
    strftime(buf, len, "%a, %d %b %Y %H:%M:%S GMT", tm);
}

/* Return MIME type for a file extension */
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

/* Send a plain error response */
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

/* ── core request handler ────────────────────────────────────────────── */

static void handle_request(int conn_fd, const char *www_root) {

    /* ── 1. Read the request headers ─────────────────────────────────── */
    char buf[RECV_BUF_SIZE + 1];
    memset(buf, 0, sizeof(buf));
    int  total = 0;
    int  found = 0;   /* did we see \r\n\r\n ? */

    while (total < RECV_BUF_SIZE) {
        ssize_t n = read(conn_fd, buf + total, RECV_BUF_SIZE - total);
        if (n <= 0) return;   /* connection closed or error */
        total += n;
        /* look for end-of-headers */
        if (memmem(buf, total, "\r\n\r\n", 4)) { found = 1; break; }
    }

    if (!found) {
        /* headers too large */
        send_error(conn_fd, 400, "Bad Request");
        return;
    }

    /* ── 2. Parse ─────────────────────────────────────────────────────── */
    Request *req = parse(buf, total, conn_fd);
    if (!req) {
        send_error(conn_fd, 400, "Bad Request");
        return;
    }

    /* ── 3. Check HTTP version ────────────────────────────────────────── */
    if (strcmp(req->http_version, "HTTP/1.1") != 0 &&
        strcmp(req->http_version, "HTTP/1.0") != 0) {
        send_error(conn_fd, 505, "HTTP Version Not Supported");
        free(req->headers); free(req);
        return;
    }

    /* ── 4. Check method ──────────────────────────────────────────────── */
    int is_head = (strcmp(req->http_method, "HEAD") == 0);
    int is_get  = (strcmp(req->http_method, "GET")  == 0);

    if (!is_get && !is_head) {
        send_error(conn_fd, 501, "Not Implemented");
        free(req->headers); free(req);
        return;
    }

    /* ── 5. Build filesystem path ─────────────────────────────────────── */
    char filepath[4096 + 256];

    /* If URI ends with '/', serve index.html */
    const char *uri = req->http_uri;
    if (uri[strlen(uri) - 1] == '/') {
        snprintf(filepath, sizeof(filepath), "%s%sindex.html", www_root, uri);
    } else {
        snprintf(filepath, sizeof(filepath), "%s%s", www_root, uri);
    }

    /* ── 6. Stat the file ─────────────────────────────────────────────── */
    struct stat st;
    if (stat(filepath, &st) < 0 || !S_ISREG(st.st_mode)) {
        send_error(conn_fd, 404, "Not Found");
        free(req->headers); free(req);
        return;
    }

    /* ── 7. Build and send response headers ───────────────────────────── */
    char date[64], last_mod[64];
    http_date(date, sizeof(date));

    struct tm *lm = gmtime(&st.st_mtime);
    strftime(last_mod, sizeof(last_mod), "%a, %d %b %Y %H:%M:%S GMT", lm);

    char hdr[1024];
    int  hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Date: %s\r\n"
        "Server: icws/1.0\r\n"
        "Connection: close\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %ld\r\n"
        "Last-Modified: %s\r\n"
        "\r\n",
        date, mime_type(filepath), (long)st.st_size, last_mod);

    write_all(conn_fd, hdr, hlen);

    /* ── 8. Send body (GET only) ──────────────────────────────────────── */
    if (is_get) {
        int file_fd = open(filepath, O_RDONLY);
        if (file_fd < 0) {
            /* Rare: file disappeared between stat and open */
            free(req->headers); free(req);
            return;
        }
        char fbuf[SEND_BUF_SIZE];
        ssize_t nr;
        while ((nr = read(file_fd, fbuf, sizeof(fbuf))) > 0) {
            if (write_all(conn_fd, fbuf, nr) < 0) break;
        }
        close(file_fd);
    }

    free(req->headers);
    free(req);
}

/* ── main ────────────────────────────────────────────────────────────── */

int main(int argc, char *argv[]) {

    /* ── signal handling (clean shutdown on Ctrl-C) ───────────────────── */
    struct sigaction sa = { .sa_handler = sig_handler };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);   /* ignore broken-pipe on write */

    /* ── parse command-line args ──────────────────────────────────────── */
    int   listen_port = -1;
    char *www_root    = NULL;

    static struct option long_opts[] = {
        { "port", required_argument, 0, 'p' },
        { "root", required_argument, 0, 'r' },
        { 0, 0, 0, 0 }
    };

    int opt, idx;
    while ((opt = getopt_long(argc, argv, "p:r:", long_opts, &idx)) != -1) {
        switch (opt) {
            case 'p': listen_port = atoi(optarg); break;
            case 'r': www_root    = optarg;       break;
            default:
                fprintf(stderr, "Usage: %s --port <port> --root <wwwRoot>\n", argv[0]);
                return 1;
        }
    }

    if (listen_port < 1 || !www_root) {
        fprintf(stderr, "Usage: %s --port <port> --root <wwwRoot>\n", argv[0]);
        return 1;
    }

    /* ── create listening socket ──────────────────────────────────────── */
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); return 1; }

    /* Allow reuse so we can restart quickly without "Address already in use" */
    int yes = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(listen_port),
        .sin_addr.s_addr = INADDR_ANY
    };

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(listen_fd, BACKLOG) < 0) {
        perror("listen"); return 1;
    }

    printf("icws listening on port %d, serving %s\n", listen_port, www_root);

    /* ── accept loop ──────────────────────────────────────────────────── */
    while (running) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int conn_fd = accept(listen_fd,
                             (struct sockaddr *)&client_addr, &client_len);
        if (conn_fd < 0) {
            if (errno == EINTR) continue;   /* interrupted by signal */
            perror("accept");
            continue;
        }

        handle_request(conn_fd, www_root);
        close(conn_fd);
    }

    close(listen_fd);
    printf("icws shutting down.\n");
    return 0;
}