/*
 * icws.c  —  IC Web Server, Milestone 1
 * Sequential HTTP/1.1 server for static GET/HEAD requests.
 * Supports persistent (keep-alive) connections.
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
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>

#include "parse.h"

/* ── tunables ────────────────────────────────────────────────────────── */
#define BACKLOG        128
#define RECV_BUF_SIZE  8192   /* max header size we accept          */
#define SEND_BUF_SIZE  65536  /* file-copy buffer                   */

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

/* RFC-1123 date string into buf (must be >= 30 bytes) */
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

/*
 * Look up a named header value in the parsed request.
 * Returns NULL if not found. Case-insensitive.
 */
static const char *find_header(Request *req, const char *name) {
    for (int i = 0; i < req->header_count; i++) {
        if (strcasecmp(req->headers[i].header_name, name) == 0)
            return req->headers[i].header_value;
    }
    return NULL;
}

/*
 * Resolve the URI to a real filesystem path under www_root.
 * Returns 0 on success (filepath filled), -1 if the path is unsafe
 * (e.g. tries to escape www_root with "/../").
 */
static int resolve_path(const char *www_root, const char *uri,
                        char *filepath, size_t filepath_sz) {
    /* Build candidate path */
    if (uri[strlen(uri) - 1] == '/')
        snprintf(filepath, filepath_sz, "%s%sindex.html", www_root, uri);
    else
        snprintf(filepath, filepath_sz, "%s%s", www_root, uri);

    /* Resolve symlinks / ".." with realpath */
    char resolved[4096];
    if (realpath(filepath, resolved) == NULL)
        return -1;   /* file doesn't exist or I/O error */

    /* Make sure the resolved path is still under www_root */
    char root_resolved[4096];
    if (realpath(www_root, root_resolved) == NULL)
        return -1;

    size_t root_len = strlen(root_resolved);
    if (strncmp(resolved, root_resolved, root_len) != 0)
        return -1;   /* path escapes www_root */

    strncpy(filepath, resolved, filepath_sz - 1);
    filepath[filepath_sz - 1] = '\0';
    return 0;
}

/* ── core request handler ────────────────────────────────────────────── */

/*
 * Handle one HTTP request on conn_fd.
 * Returns 1 if the connection should be kept alive, 0 to close.
 */
static int handle_one_request(int conn_fd, const char *www_root,
                               char *leftover, int *leftover_len) {
    /* ── 1. Read headers, accumulating until \r\n\r\n ────────────────── */
    char buf[RECV_BUF_SIZE + 1];
    int  total = 0;
    int  found = 0;

    /* Carry over any bytes from the previous request on this connection */
    if (*leftover_len > 0) {
        memcpy(buf, leftover, *leftover_len);
        total = *leftover_len;
        *leftover_len = 0;
        /* Check if we already have a complete header block */
        if (memmem(buf, total, "\r\n\r\n", 4)) found = 1;
    }

    while (!found && total < RECV_BUF_SIZE) {
        ssize_t n = read(conn_fd, buf + total, RECV_BUF_SIZE - total);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;   /* connection closed by client */
        total += n;
        if (memmem(buf, total, "\r\n\r\n", 4)) { found = 1; break; }
    }

    if (!found) {
        send_error(conn_fd, 400, "Bad Request");
        return 0;
    }

    /* Locate exactly where the header block ends */
    char *hdr_end = memmem(buf, total, "\r\n\r\n", 4);
    int   hdr_len = (int)(hdr_end - buf) + 4;   /* includes trailing \r\n\r\n */

    /* Anything beyond the header block belongs to the next request */
    int excess = total - hdr_len;
    if (excess > 0) {
        memcpy(leftover, buf + hdr_len, excess);
        *leftover_len = excess;
    }

    /* ── 2. Parse ─────────────────────────────────────────────────────── */
    buf[hdr_len] = '\0';
    Request *req = parse(buf, hdr_len, conn_fd);
    if (!req) {
        send_error(conn_fd, 400, "Bad Request");
        return 0;
    }

    /* ── 3. Check HTTP version ────────────────────────────────────────── */
    int http11 = (strcmp(req->http_version, "HTTP/1.1") == 0);
    int http10 = (strcmp(req->http_version, "HTTP/1.0") == 0);
    if (!http11 && !http10) {
        send_error(conn_fd, 505, "HTTP Version Not Supported");
        free(req->headers); free(req);
        return 0;
    }

    /* ── 4. Determine connection persistence ──────────────────────────── */
    /*
     * HTTP/1.1 defaults to keep-alive unless the client says "close".
     * HTTP/1.0 defaults to close unless the client says "keep-alive".
     */
    int keep_alive = http11;   /* default */
    const char *conn_hdr = find_header(req, "Connection");
    if (conn_hdr) {
        if (strcasecmp(conn_hdr, "close")      == 0) keep_alive = 0;
        if (strcasecmp(conn_hdr, "keep-alive") == 0) keep_alive = 1;
    }

    /* ── 5. Check method ──────────────────────────────────────────────── */
    int is_head = (strcmp(req->http_method, "HEAD") == 0);
    int is_get  = (strcmp(req->http_method, "GET")  == 0);

    if (!is_get && !is_head) {
        send_error(conn_fd, 501, "Not Implemented");
        free(req->headers); free(req);
        return keep_alive;
    }

    /* ── 6. Build filesystem path (with path-traversal protection) ────── */
    char filepath[4096];
    if (resolve_path(www_root, req->http_uri, filepath, sizeof(filepath)) < 0) {
        send_error(conn_fd, 404, "Not Found");
        free(req->headers); free(req);
        return keep_alive;
    }

    /* ── 7. Stat the file ─────────────────────────────────────────────── */
    struct stat st;
    if (stat(filepath, &st) < 0 || !S_ISREG(st.st_mode)) {
        send_error(conn_fd, 404, "Not Found");
        free(req->headers); free(req);
        return keep_alive;
    }

    /* ── 8. Build and send response headers ───────────────────────────── */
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

    /* ── 9. Send body (GET only) ──────────────────────────────────────── */
    if (is_get) {
        int file_fd = open(filepath, O_RDONLY);
        if (file_fd < 0) {
            free(req->headers); free(req);
            return 0;
        }
        char fbuf[SEND_BUF_SIZE];
        ssize_t nr;
        while ((nr = read(file_fd, fbuf, sizeof(fbuf))) > 0) {
            if (write_all(conn_fd, fbuf, (size_t)nr) < 0) break;
        }
        close(file_fd);
    }

    free(req->headers);
    free(req);
    return keep_alive;
}

/* ── connection handler (loops over pipelined requests) ─────────────── */
static void handle_connection(int conn_fd, const char *www_root) {
    char leftover[RECV_BUF_SIZE];
    int  leftover_len = 0;

    /* Keep serving requests on this connection until it's time to close */
    while (handle_one_request(conn_fd, www_root, leftover, &leftover_len))
        ;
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
                fprintf(stderr,
                    "Usage: %s --port <port> --root <wwwRoot>\n", argv[0]);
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
            if (errno == EINTR) continue;
            perror("accept");
            continue;
        }

        handle_connection(conn_fd, www_root);
        close(conn_fd);
    }

    close(listen_fd);
    printf("icws shutting down.\n");
    return 0;
}