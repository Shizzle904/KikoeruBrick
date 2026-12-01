#define _POSIX_C_SOURCE 200809L

#include "http.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#define HTTP_TIMEOUT_SEC   10
#define HTTP_TIMEOUT_MS    10000
#define HTTP_MAX_HDR_BYTES (64U * 1024U)
#define HTTP_MAX_BODY_BYTES (64U * 1024U * 1024U)
#define HTTP_MAX_REDIRECTS 3

typedef struct {
    char host[256];
    int port;
    char path[2048];
} ParsedUrl;

typedef struct {
    int fd;
    uint8_t *buf;
    size_t len;
    size_t pos;
    int eof;
    int err;
} SockReader;

static void set_error(HttpResponse *out, const char *msg)
{
    if (out) {
        snprintf(out->error, sizeof(out->error), "%s", msg ? msg : "unknown error");
    }
}

static const char *ci_strstr(const char *haystack, const char *needle)
{
    size_t nlen;
    if (!haystack || !needle) {
        return NULL;
    }
    nlen = strlen(needle);
    if (nlen == 0) {
        return haystack;
    }
    for (; *haystack; haystack++) {
        if (strncasecmp(haystack, needle, nlen) == 0) {
            return haystack;
        }
    }
    return NULL;
}

static int parse_url(const char *url, ParsedUrl *u, char *err, size_t err_sz)
{
    const char *p;
    const char *host_start;
    const char *host_end;
    const char *port_start = NULL;
    const char *path_start;
    const char *hash;
    size_t host_len;
    size_t path_len;

    if (!url || !u) {
        snprintf(err, err_sz, "Invalid URL");
        return -1;
    }

    if (strncasecmp(url, "https://", 8) == 0) {
        snprintf(err, err_sz, "HTTPS is not supported");
        return -1;
    }
    if (strncasecmp(url, "http://", 7) != 0) {
        snprintf(err, err_sz, "URL must start with http://");
        return -1;
    }

    p = url + 7;
    if (*p == '\0') {
        snprintf(err, err_sz, "Empty host in URL");
        return -1;
    }

    u->port = 80;

    if (*p == '[') {
        /* IPv6 literal */
        const char *rb = strchr(p + 1, ']');
        if (!rb) {
            snprintf(err, err_sz, "Malformed IPv6 host");
            return -1;
        }
        host_start = p + 1;
        host_end = rb;
        p = rb + 1;
        if (*p == ':') {
            port_start = p + 1;
        }
    } else {
        host_start = p;
        while (*p && *p != '/' && *p != '?' && *p != '#' && *p != ':') {
            p++;
        }
        host_end = p;
        if (*p == ':') {
            port_start = p + 1;
        }
    }

    host_len = (size_t)(host_end - host_start);
    if (host_len == 0 || host_len >= sizeof(u->host)) {
        snprintf(err, err_sz, "Invalid host length");
        return -1;
    }
    memcpy(u->host, host_start, host_len);
    u->host[host_len] = '\0';

    if (port_start) {
        char *endp = NULL;
        long port_val;
        if (!isdigit((unsigned char)*port_start)) {
            snprintf(err, err_sz, "Invalid port in URL");
            return -1;
        }
        port_val = strtol(port_start, &endp, 10);
        if (port_val < 1 || port_val > 65535) {
            snprintf(err, err_sz, "Port out of range");
            return -1;
        }
        u->port = (int)port_val;
        p = endp;
    }

    if (*p == '\0' || *p == '#') {
        snprintf(u->path, sizeof(u->path), "/");
        return 0;
    }

    path_start = p;
    hash = strchr(path_start, '#');
    path_len = hash ? (size_t)(hash - path_start) : strlen(path_start);

    if (*path_start == '?') {
        if (path_len + 2 > sizeof(u->path)) {
            snprintf(err, err_sz, "URL path too long");
            return -1;
        }
        u->path[0] = '/';
        memcpy(u->path + 1, path_start, path_len);
        u->path[1 + path_len] = '\0';
    } else if (*path_start == '/') {
        if (path_len + 1 > sizeof(u->path)) {
            snprintf(err, err_sz, "URL path too long");
            return -1;
        }
        memcpy(u->path, path_start, path_len);
        u->path[path_len] = '\0';
    } else {
        snprintf(err, err_sz, "Malformed URL path");
        return -1;
    }

    return 0;
}

static int set_socket_timeouts(int fd)
{
    struct timeval tv;
    tv.tv_sec = HTTP_TIMEOUT_SEC;
    tv.tv_usec = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        return -1;
    }
    return 0;
}

static int connect_with_timeout(int fd, const struct sockaddr *addr, socklen_t addrlen)
{
    int flags;
    int rc;

    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }

    rc = connect(fd, addr, addrlen);
    if (rc < 0) {
        if (errno != EINPROGRESS) {
            fcntl(fd, F_SETFL, flags);
            return -1;
        }
        for (;;) {
            struct pollfd pfd;
            int prc;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            prc = poll(&pfd, 1, HTTP_TIMEOUT_MS);
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fcntl(fd, F_SETFL, flags);
                return -1;
            }
            if (prc == 0) {
                errno = ETIMEDOUT;
                fcntl(fd, F_SETFL, flags);
                return -1;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL | POLLOUT)) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) < 0) {
                    fcntl(fd, F_SETFL, flags);
                    return -1;
                }
                if (so_err != 0) {
                    errno = so_err;
                    fcntl(fd, F_SETFL, flags);
                    return -1;
                }
                break;
            }
        }
    }

    if (fcntl(fd, F_SETFL, flags) < 0) {
        return -1;
    }
    set_socket_timeouts(fd);
    return 0;
}

static int dial_host(const char *host, int port, char *err, size_t err_sz)
{
    struct in_addr ipv4;
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *rp;
    char port_str[16];
    int gai_rc;

    /* Fast path for numeric IPv4 addresses */
    if (inet_pton(AF_INET, host, &ipv4) == 1) {
        struct sockaddr_in sin;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            snprintf(err, err_sz, "socket() failed: %s", strerror(errno));
            return -1;
        }
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons((uint16_t)port);
        sin.sin_addr = ipv4;
        if (connect_with_timeout(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
            snprintf(err, err_sz, "connect() failed: %s", strerror(errno));
            close(fd);
            return -1;
        }
        return fd;
    }

    snprintf(port_str, sizeof(port_str), "%d", port);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    gai_rc = getaddrinfo(host, port_str, &hints, &res);
    if (gai_rc != 0) {
        snprintf(err, err_sz, "DNS failed: %s", gai_strerror(gai_rc));
        return -1;
    }

    for (rp = res; rp != NULL; rp = rp->ai_next) {
        int fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect_with_timeout(fd, rp->ai_addr, rp->ai_addrlen) == 0) {
            freeaddrinfo(res);
            return fd;
        }
        close(fd);
    }

    freeaddrinfo(res);
    snprintf(err, err_sz, "Unable to connect to %.64s:%d", host, port);
    return -1;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static ssize_t recv_raw(int fd, void *buf, size_t cap)
{
    for (;;) {
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        return n;
    }
}

static int sr_fill(SockReader *sr)
{
    uint8_t tmp[4096];
    ssize_t n;

    if (sr->eof || sr->err) {
        return -1;
    }
    n = recv_raw(sr->fd, tmp, sizeof(tmp));
    if (n < 0) {
        sr->err = 1;
        return -1;
    }
    if (n == 0) {
        sr->eof = 1;
        return 0;
    }

    if (sr->pos > 0) {
        size_t rem = sr->len - sr->pos;
        if (rem > 0) {
            memmove(sr->buf, sr->buf + sr->pos, rem);
        }
        sr->len = rem;
        sr->pos = 0;
    }

    uint8_t *nbuf = (uint8_t *)realloc(sr->buf, sr->len + (size_t)n);
    if (!nbuf) {
        sr->err = 1;
        return -1;
    }
    sr->buf = nbuf;
    memcpy(sr->buf + sr->len, tmp, (size_t)n);
    sr->len += (size_t)n;
    return 1;
}

static int sr_read_byte(SockReader *sr)
{
    while (sr->pos >= sr->len) {
        int r = sr_fill(sr);
        if (r <= 0) {
            return -1;
        }
    }
    return (int)sr->buf[sr->pos++];
}

static int sr_read_line(SockReader *sr, char *line, size_t cap)
{
    size_t i = 0;
    for (;;) {
        int c = sr_read_byte(sr);
        if (c < 0) {
            return -1;
        }
        if (c == '\n') {
            if (i > 0 && line[i - 1] == '\r') {
                i--;
            }
            line[i] = '\0';
            return 0;
        }
        if (i + 1 < cap) {
            line[i++] = (char)c;
        } else {
            return -1;
        }
    }
}

static int sr_read_exact(SockReader *sr, uint8_t *dst, size_t n)
{
    size_t got = 0;

    if (sr->pos < sr->len) {
        size_t avail = sr->len - sr->pos;
        size_t take = avail < n ? avail : n;
        memcpy(dst, sr->buf + sr->pos, take);
        sr->pos += take;
        got += take;
    }

    while (got < n) {
        ssize_t r = recv_raw(sr->fd, dst + got, n - got);
        if (r < 0) {
            sr->err = 1;
            return -1;
        }
        if (r == 0) {
            sr->eof = 1;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int read_body_chunked(SockReader *sr, uint8_t **out_buf, size_t *out_len)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    size_t cap = 0;

    for (;;) {
        char line[256];
        char *endp = NULL;
        unsigned long long chunk_sz;
        uint8_t *nbuf;

        if (sr_read_line(sr, line, sizeof(line)) < 0) {
            free(buf);
            return -1;
        }

        if (!isxdigit((unsigned char)line[0])) {
            free(buf);
            return -1;
        }

        errno = 0;
        chunk_sz = strtoull(line, &endp, 16);
        if (errno != 0 || endp == line) {
            free(buf);
            return -1;
        }
        while (*endp == ' ' || *endp == '\t') {
            endp++;
        }
        if (*endp != '\0' && *endp != ';') {
            free(buf);
            return -1;
        }

        if (chunk_sz == 0) {
            break;
        }
        if (chunk_sz > HTTP_MAX_BODY_BYTES || len > HTTP_MAX_BODY_BYTES - (size_t)chunk_sz) {
            free(buf);
            return -1;
        }

        if (len + (size_t)chunk_sz + 1 > cap) {
            size_t new_cap = cap ? cap : 4096;
            while (new_cap < len + (size_t)chunk_sz + 1) {
                if (new_cap > HTTP_MAX_BODY_BYTES / 2) {
                    new_cap = HTTP_MAX_BODY_BYTES + 1;
                    break;
                }
                new_cap *= 2;
            }
            if (new_cap < len + (size_t)chunk_sz + 1) {
                new_cap = len + (size_t)chunk_sz + 1;
            }
            nbuf = (uint8_t *)realloc(buf, new_cap);
            if (!nbuf) {
                free(buf);
                return -1;
            }
            buf = nbuf;
            cap = new_cap;
        }

        if (sr_read_exact(sr, buf + len, (size_t)chunk_sz) < 0) {
            free(buf);
            return -1;
        }
        len += (size_t)chunk_sz;

        /* Consume trailing CRLF after chunk payload */
        if (sr_read_line(sr, line, sizeof(line)) < 0 || line[0] != '\0') {
            free(buf);
            return -1;
        }
    }

    if (!buf) {
        buf = (uint8_t *)malloc(1);
        if (!buf) {
            return -1;
        }
    }
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return 0;
}

static int read_body_content_length(SockReader *sr, uint64_t content_len, uint8_t **out_buf, size_t *out_len)
{
    uint8_t *buf;

    if (content_len > HTTP_MAX_BODY_BYTES) {
        return -1;
    }

    buf = (uint8_t *)malloc((size_t)content_len + 1);
    if (!buf) {
        return -1;
    }

    if (content_len > 0) {
        if (sr_read_exact(sr, buf, (size_t)content_len) < 0) {
            free(buf);
            return -1;
        }
    }
    buf[content_len] = '\0';
    *out_buf = buf;
    *out_len = (size_t)content_len;
    return 0;
}

static int read_body_until_eof(SockReader *sr, uint8_t **out_buf, size_t *out_len)
{
    uint8_t *buf = NULL;
    size_t len = 0;
    size_t cap = 0;

    if (sr->pos < sr->len) {
        size_t rem = sr->len - sr->pos;
        if (rem > HTTP_MAX_BODY_BYTES) {
            return -1;
        }
        cap = rem + 4096;
        if (cap > HTTP_MAX_BODY_BYTES + 1) {
            cap = HTTP_MAX_BODY_BYTES + 1;
        }
        buf = (uint8_t *)malloc(cap);
        if (!buf) {
            return -1;
        }
        memcpy(buf, sr->buf + sr->pos, rem);
        len = rem;
        sr->pos = sr->len;
    } else {
        cap = 4096;
        buf = (uint8_t *)malloc(cap);
        if (!buf) {
            return -1;
        }
    }

    for (;;) {
        uint8_t tmp[4096];
        ssize_t n = recv_raw(sr->fd, tmp, sizeof(tmp));
        if (n < 0) {
            free(buf);
            return -1;
        }
        if (n == 0) {
            break;
        }
        if ((size_t)n > HTTP_MAX_BODY_BYTES - len) {
            free(buf);
            return -1;
        }
        if (len + (size_t)n + 1 > cap) {
            size_t new_cap = cap * 2;
            while (new_cap < len + (size_t)n + 1) {
                if (new_cap > HTTP_MAX_BODY_BYTES / 2) {
                    new_cap = HTTP_MAX_BODY_BYTES + 1;
                    break;
                }
                new_cap *= 2;
            }
            if (new_cap < len + (size_t)n + 1) {
                new_cap = len + (size_t)n + 1;
            }
            uint8_t *nbuf = (uint8_t *)realloc(buf, new_cap);
            if (!nbuf) {
                free(buf);
                return -1;
            }
            buf = nbuf;
            cap = new_cap;
        }
        memcpy(buf + len, tmp, (size_t)n);
        len += (size_t)n;
    }

    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return 0;
}

typedef struct {
    int status;
    int is_chunked;
    int has_content_length;
    uint64_t content_length;
    char location[2048];
} ParsedHeaders;

static int parse_headers(const char *hdr_text, size_t hdr_len, ParsedHeaders *ph)
{
    const char *p = hdr_text;
    const char *end = hdr_text + hdr_len;
    const char *eol;
    int first_line = 1;

    memset(ph, 0, sizeof(*ph));

    while (p < end) {
        const char *line_end;
        size_t line_len;

        eol = (const char *)memchr(p, '\n', (size_t)(end - p));
        line_end = eol ? eol : end;
        line_len = (size_t)(line_end - p);
        if (line_len > 0 && p[line_len - 1] == '\r') {
            line_len--;
        }

        if (first_line) {
            first_line = 0;
            /* Expected: HTTP/1.x NNN ... */
            if (line_len < 12 || strncasecmp(p, "HTTP/1.", 7) != 0) {
                return -1;
            }
            const char *sp = (const char *)memchr(p, ' ', line_len);
            if (!sp) {
                return -1;
            }
            while (sp < p + line_len && *sp == ' ') {
                sp++;
            }
            if (sp + 3 > p + line_len ||
                !isdigit((unsigned char)sp[0]) ||
                !isdigit((unsigned char)sp[1]) ||
                !isdigit((unsigned char)sp[2])) {
                return -1;
            }
            ph->status = (sp[0] - '0') * 100 + (sp[1] - '0') * 10 + (sp[2] - '0');
        } else if (line_len > 0) {
            const char *colon = (const char *)memchr(p, ':', line_len);
            if (colon) {
                size_t klen = (size_t)(colon - p);
                const char *val = colon + 1;
                size_t vlen = (size_t)((p + line_len) - val);

                while (vlen > 0 && (*val == ' ' || *val == '\t')) {
                    val++;
                    vlen--;
                }
                while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) {
                    vlen--;
                }

                if (klen == 14 && strncasecmp(p, "Content-Length", 14) == 0) {
                    char num_buf[32];
                    if (vlen > 0 && vlen < sizeof(num_buf)) {
                        char *ep = NULL;
                        unsigned long long cl;
                        memcpy(num_buf, val, vlen);
                        num_buf[vlen] = '\0';
                        errno = 0;
                        cl = strtoull(num_buf, &ep, 10);
                        if (errno == 0 && ep && *ep == '\0') {
                            ph->has_content_length = 1;
                            ph->content_length = (uint64_t)cl;
                        }
                    }
                } else if (klen == 17 && strncasecmp(p, "Transfer-Encoding", 17) == 0) {
                    char te_buf[128];
                    size_t copy_len = vlen < sizeof(te_buf) - 1 ? vlen : sizeof(te_buf) - 1;
                    memcpy(te_buf, val, copy_len);
                    te_buf[copy_len] = '\0';
                    if (ci_strstr(te_buf, "chunked") != NULL) {
                        ph->is_chunked = 1;
                    }
                } else if (klen == 8 && strncasecmp(p, "Location", 8) == 0) {
                    size_t copy_len = vlen < sizeof(ph->location) - 1 ? vlen : sizeof(ph->location) - 1;
                    memcpy(ph->location, val, copy_len);
                    ph->location[copy_len] = '\0';
                }
            }
        }

        if (!eol) {
            break;
        }
        p = eol + 1;
    }

    return ph->status > 0 ? 0 : -1;
}

static int find_header_end(const uint8_t *buf, size_t len, size_t *hdr_end, size_t *sep_len)
{
    size_t i;
    for (i = 0; i + 1 < len; i++) {
        if (i + 3 < len && buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            *hdr_end = i;
            *sep_len = 4;
            return 1;
        }
        if (buf[i] == '\n' && buf[i + 1] == '\n') {
            *hdr_end = i;
            *sep_len = 2;
            return 1;
        }
    }
    return 0;
}

static int build_redirect_url(const ParsedUrl *cur, const char *location, char *dst, size_t dst_sz)
{
    if (strncasecmp(location, "http://", 7) == 0 || strncasecmp(location, "https://", 8) == 0) {
        if (strlen(location) >= dst_sz) {
            return -1;
        }
        snprintf(dst, dst_sz, "%s", location);
        return 0;
    }

    if (location[0] == '/') {
        int n;
        if (cur->port == 80) {
            n = snprintf(dst, dst_sz, "http://%s%s", cur->host, location);
        } else {
            n = snprintf(dst, dst_sz, "http://%s:%d%s", cur->host, cur->port, location);
        }
        return (n > 0 && (size_t)n < dst_sz) ? 0 : -1;
    }

    /* Relative to current path directory */
    {
        char base_path[2048];
        char *last_slash;
        int n;
        snprintf(base_path, sizeof(base_path), "%s", cur->path);
        last_slash = strrchr(base_path, '/');
        if (last_slash) {
            last_slash[1] = '\0';
        } else {
            snprintf(base_path, sizeof(base_path), "/");
        }
        if (cur->port == 80) {
            n = snprintf(dst, dst_sz, "http://%s%s%s", cur->host, base_path, location);
        } else {
            n = snprintf(dst, dst_sz, "http://%s:%d%s%s", cur->host, cur->port, base_path, location);
        }
        return (n > 0 && (size_t)n < dst_sz) ? 0 : -1;
    }
}

static int open_http_response(const char *method, const ParsedUrl *u,
                              const char *bearer_token, const char *body,
                              const char *content_type, uint64_t range_start,
                              int *fd_out, uint8_t **hdr_buf_out,
                              size_t *hdr_len_out, size_t *hdr_end_out,
                              size_t *sep_len_out, ParsedHeaders *ph_out,
                              char *err_out, size_t err_sz)
{
    int fd;
    char *req_buf = NULL;
    size_t req_cap = 4096;
    size_t req_len = 0;
    size_t body_len = body ? strlen(body) : 0;
    int n;

    uint8_t *hdr_buf = NULL;
    size_t hdr_cap = 4096;
    size_t hdr_len = 0;
    size_t hdr_end = 0;
    size_t sep_len = 0;
    int found_hdr = 0;

    fd = dial_host(u->host, u->port, err_out, err_sz);
    if (fd < 0) {
        return -1;
    }

    req_cap = 1024 + strlen(u->path) + strlen(u->host) +
              (bearer_token ? strlen(bearer_token) : 0) +
              (content_type ? strlen(content_type) : 0);
    req_buf = (char *)malloc(req_cap);
    if (!req_buf) {
        snprintf(err_out, err_sz, "Out of memory");
        close(fd);
        return -1;
    }

    if (u->port == 80) {
        n = snprintf(req_buf, req_cap,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "User-Agent: KikoeruBrick/0.1\r\n"
                     "Accept: */*\r\n"
                     "Connection: close\r\n",
                     method, u->path, u->host);
    } else {
        n = snprintf(req_buf, req_cap,
                     "%s %s HTTP/1.1\r\n"
                     "Host: %s:%d\r\n"
                     "User-Agent: KikoeruBrick/0.1\r\n"
                     "Accept: */*\r\n"
                     "Connection: close\r\n",
                     method, u->path, u->host, u->port);
    }
    if (n < 0 || (size_t)n >= req_cap) {
        free(req_buf);
        snprintf(err_out, err_sz, "Request header too large");
        close(fd);
        return -1;
    }
    req_len = (size_t)n;

    if (bearer_token && bearer_token[0] != '\0') {
        n = snprintf(req_buf + req_len, req_cap - req_len,
                     "Authorization: Bearer %s\r\n", bearer_token);
        if (n < 0 || (size_t)n >= req_cap - req_len) {
            free(req_buf);
            snprintf(err_out, err_sz, "Authorization header too large");
            close(fd);
            return -1;
        }
        req_len += (size_t)n;
    }

    if (range_start > 0) {
        n = snprintf(req_buf + req_len, req_cap - req_len,
                     "Range: bytes=%llu-\r\n", (unsigned long long)range_start);
        if (n < 0 || (size_t)n >= req_cap - req_len) {
            free(req_buf);
            snprintf(err_out, err_sz, "Range header too large");
            close(fd);
            return -1;
        }
        req_len += (size_t)n;
    }

    if (body != NULL) {
        if (content_type && content_type[0] != '\0') {
            n = snprintf(req_buf + req_len, req_cap - req_len,
                         "Content-Type: %s\r\n", content_type);
            if (n < 0 || (size_t)n >= req_cap - req_len) {
                free(req_buf);
                snprintf(err_out, err_sz, "Content-Type header too large");
                close(fd);
                return -1;
            }
            req_len += (size_t)n;
        }
        n = snprintf(req_buf + req_len, req_cap - req_len,
                     "Content-Length: %zu\r\n", body_len);
        if (n < 0 || (size_t)n >= req_cap - req_len) {
            free(req_buf);
            snprintf(err_out, err_sz, "Content-Length header too large");
            close(fd);
            return -1;
        }
        req_len += (size_t)n;
    }

    if (req_len + 2 >= req_cap) {
        free(req_buf);
        snprintf(err_out, err_sz, "Request buffer overflow");
        close(fd);
        return -1;
    }
    req_buf[req_len++] = '\r';
    req_buf[req_len++] = '\n';

    if (send_all(fd, req_buf, req_len) < 0) {
        snprintf(err_out, err_sz, "send() failed: %s", strerror(errno));
        free(req_buf);
        close(fd);
        return -1;
    }
    free(req_buf);

    if (body != NULL && body_len > 0) {
        if (send_all(fd, body, body_len) < 0) {
            snprintf(err_out, err_sz, "send() body failed: %s", strerror(errno));
            close(fd);
            return -1;
        }
    }

    hdr_buf = (uint8_t *)malloc(hdr_cap);
    if (!hdr_buf) {
        snprintf(err_out, err_sz, "Out of memory");
        close(fd);
        return -1;
    }

    for (;;) {
        ssize_t r;
        if (hdr_len >= hdr_cap) {
            if (hdr_cap >= HTTP_MAX_HDR_BYTES) {
                snprintf(err_out, err_sz, "Response headers too large");
                free(hdr_buf);
                close(fd);
                return -1;
            }
            size_t new_cap = hdr_cap * 2;
            if (new_cap > HTTP_MAX_HDR_BYTES) {
                new_cap = HTTP_MAX_HDR_BYTES;
            }
            uint8_t *nbuf = (uint8_t *)realloc(hdr_buf, new_cap);
            if (!nbuf) {
                snprintf(err_out, err_sz, "Out of memory");
                free(hdr_buf);
                close(fd);
                return -1;
            }
            hdr_buf = nbuf;
            hdr_cap = new_cap;
        }

        r = recv_raw(fd, hdr_buf + hdr_len, hdr_cap - hdr_len);
        if (r < 0) {
            snprintf(err_out, err_sz, "recv() failed: %s", strerror(errno));
            free(hdr_buf);
            close(fd);
            return -1;
        }
        if (r == 0) {
            break;
        }
        hdr_len += (size_t)r;
        if (find_header_end(hdr_buf, hdr_len, &hdr_end, &sep_len)) {
            found_hdr = 1;
            break;
        }
    }

    if (!found_hdr) {
        snprintf(err_out, err_sz, "Incomplete HTTP response headers");
        free(hdr_buf);
        close(fd);
        return -1;
    }

    if (parse_headers((const char *)hdr_buf, hdr_end, ph_out) < 0) {
        snprintf(err_out, err_sz, "Malformed HTTP status line");
        free(hdr_buf);
        close(fd);
        return -1;
    }

    *fd_out = fd;
    *hdr_buf_out = hdr_buf;
    *hdr_len_out = hdr_len;
    *hdr_end_out = hdr_end;
    *sep_len_out = sep_len;
    return 0;
}

static int perform_single_http(const char *method, const ParsedUrl *u,
                               const char *bearer_token, const char *body,
                               const char *content_type, int allow_redirect_skip,
                               HttpResponse *out, ParsedHeaders *ph_out)
{
    int fd = -1;
    uint8_t *hdr_buf = NULL;
    size_t hdr_len = 0;
    size_t hdr_end = 0;
    size_t sep_len = 0;
    SockReader sr;

    if (open_http_response(method, u, bearer_token, body, content_type, 0,
                           &fd, &hdr_buf, &hdr_len, &hdr_end, &sep_len,
                           ph_out, out->error, sizeof(out->error)) < 0) {
        return -1;
    }

    out->status = ph_out->status;

    /* If redirecting, skip body read and let caller follow Location */
    if (allow_redirect_skip &&
        (ph_out->status == 301 || ph_out->status == 302 ||
         ph_out->status == 307 || ph_out->status == 308) &&
        ph_out->location[0] != '\0') {
        free(hdr_buf);
        close(fd);
        return 0;
    }

    if (ph_out->status == 204 || ph_out->status == 304 || strcasecmp(method, "HEAD") == 0) {
        out->body = (uint8_t *)malloc(1);
        if (!out->body) {
            set_error(out, "Out of memory");
            free(hdr_buf);
            close(fd);
            return -1;
        }
        out->body[0] = '\0';
        out->len = 0;
        free(hdr_buf);
        close(fd);
        return 0;
    }

    memset(&sr, 0, sizeof(sr));
    sr.fd = fd;
    sr.buf = hdr_buf;
    sr.len = hdr_len;
    sr.pos = hdr_end + sep_len;

    int body_rc;
    if (ph_out->is_chunked) {
        body_rc = read_body_chunked(&sr, &out->body, &out->len);
    } else if (ph_out->has_content_length) {
        body_rc = read_body_content_length(&sr, ph_out->content_length, &out->body, &out->len);
    } else {
        body_rc = read_body_until_eof(&sr, &out->body, &out->len);
    }

    free(sr.buf);
    close(fd);

    if (body_rc < 0) {
        set_error(out, "Failed to read HTTP response body");
        out->status = 0;
        out->body = NULL;
        out->len = 0;
        return -1;
    }

    return 0;
}

int http_request(const char *method, const char *url, const char *bearer_token,
                 const char *body, const char *content_type, HttpResponse *out)
{
    char cur_url[2304];
    char cur_method[16];
    const char *cur_body = body;
    const char *cur_ctype = content_type;

    if (!out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));

    if (!method || !method[0] || !url || !url[0]) {
        set_error(out, "Invalid method or URL");
        return -1;
    }

    snprintf(cur_method, sizeof(cur_method), "%s", method);
    snprintf(cur_url, sizeof(cur_url), "%s", url);

    for (int hop = 0; hop <= HTTP_MAX_REDIRECTS; hop++) {
        ParsedUrl pu;
        ParsedHeaders ph;

        if (parse_url(cur_url, &pu, out->error, sizeof(out->error)) < 0) {
            return -1;
        }

        memset(&ph, 0, sizeof(ph));
        if (perform_single_http(cur_method, &pu, bearer_token, cur_body, cur_ctype,
                                hop < HTTP_MAX_REDIRECTS, out, &ph) < 0) {
            return -1;
        }

        if ((ph.status == 301 || ph.status == 302 ||
             ph.status == 307 || ph.status == 308) &&
            ph.location[0] != '\0' && hop < HTTP_MAX_REDIRECTS) {
            char next_url[2304];
            if (build_redirect_url(&pu, ph.location, next_url, sizeof(next_url)) < 0) {
                set_error(out, "Redirect URL too long");
                http_response_free(out);
                return -1;
            }
            if ((ph.status == 301 || ph.status == 302) && strcasecmp(cur_method, "POST") == 0) {
                snprintf(cur_method, sizeof(cur_method), "GET");
                cur_body = NULL;
                cur_ctype = NULL;
            }
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            memset(out, 0, sizeof(*out));
            continue;
        }

        return 0;
    }

    set_error(out, "Too many redirects");
    http_response_free(out);
    return -1;
}

#define DL_CHUNK_BUF 32768

static ssize_t recv_poll_cancel(int fd, void *buf, size_t cap,
                                HttpProgressFn cb, uint64_t downloaded,
                                uint64_t total, void *ud, int *aborted_out)
{
    int idle_ms = 0;
    for (;;) {
        struct pollfd pfd;
        int prc;

        if (cb && cb(downloaded, total, ud) != 0) {
            if (aborted_out) *aborted_out = 1;
            return -2;
        }
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        prc = poll(&pfd, 1, 500);
        if (prc < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (prc == 0) {
            idle_ms += 500;
            if (idle_ms >= 15000) {
                errno = ETIMEDOUT;
                return -1;
            }
            continue;
        }
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        return n;
    }
}

static int write_file_chunk(FILE *fp, const uint8_t *buf, size_t n,
                            char *err_out, size_t err_sz)
{
    if (n == 0) return 0;
    if (fwrite(buf, 1, n, fp) != n) {
        if (errno == ENOSPC) {
            snprintf(err_out, err_sz, "SD卡空间不足");
        } else {
            snprintf(err_out, err_sz, "Write failed: %s", strerror(errno));
        }
        return -1;
    }
    return 0;
}

typedef struct {
    int fd;
    uint8_t *buf;
    size_t len;
    size_t pos;
    HttpProgressFn cb;
    void *ud;
    uint64_t downloaded;
    uint64_t total_hint;
    int aborted;
} DlStreamReader;

static int dsr_read_byte(DlStreamReader *dr, char *err_out, size_t err_sz)
{
    if (dr->pos >= dr->len) {
        ssize_t n = recv_poll_cancel(dr->fd, dr->buf, 4096,
                                     dr->cb, dr->downloaded, dr->total_hint,
                                     dr->ud, &dr->aborted);
        if (n == -2) {
            snprintf(err_out, err_sz, "Cancelled");
            return -2;
        }
        if (n < 0) {
            snprintf(err_out, err_sz, "recv() failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            snprintf(err_out, err_sz, "Unexpected EOF");
            return -1;
        }
        dr->pos = 0;
        dr->len = (size_t)n;
    }
    return (int)dr->buf[dr->pos++];
}

static int dsr_read_line(DlStreamReader *dr, char *line, size_t cap,
                         char *err_out, size_t err_sz)
{
    size_t i = 0;
    for (;;) {
        int c = dsr_read_byte(dr, err_out, err_sz);
        if (c < 0) {
            return c;
        }
        if (c == '\n') {
            if (i > 0 && line[i - 1] == '\r') {
                i--;
            }
            line[i] = '\0';
            return 0;
        }
        if (i + 1 < cap) {
            line[i++] = (char)c;
        } else {
            snprintf(err_out, err_sz, "Chunk line too long");
            return -1;
        }
    }
}

static int stream_to_file_chunked(int fd, uint8_t *hdr_buf, size_t hdr_len,
                                  size_t hdr_pos, FILE *fp,
                                  HttpProgressFn cb, void *ud,
                                  char *err_out, size_t err_sz)
{
    uint8_t *io_buf = (uint8_t *)malloc(DL_CHUNK_BUF);
    if (!io_buf) {
        snprintf(err_out, err_sz, "Out of memory");
        return -1;
    }

    DlStreamReader dr;
    dr.fd = fd;
    dr.buf = hdr_buf;
    dr.len = hdr_len;
    dr.pos = hdr_pos;
    dr.cb = cb;
    dr.ud = ud;
    dr.downloaded = 0;
    dr.total_hint = 0;
    dr.aborted = 0;

    for (;;) {
        char line[256];
        char *endp = NULL;
        unsigned long long chunk_sz;
        int lrc = dsr_read_line(&dr, line, sizeof(line), err_out, err_sz);
        if (lrc < 0) {
            free(io_buf);
            return lrc;
        }
        if (!isxdigit((unsigned char)line[0])) {
            free(io_buf);
            snprintf(err_out, err_sz, "Malformed chunk header");
            return -1;
        }
        errno = 0;
        chunk_sz = strtoull(line, &endp, 16);
        if (errno != 0 || endp == line) {
            free(io_buf);
            snprintf(err_out, err_sz, "Invalid chunk size");
            return -1;
        }
        while (*endp == ' ' || *endp == '\t') endp++;
        if (*endp != '\0' && *endp != ';') {
            free(io_buf);
            snprintf(err_out, err_sz, "Invalid chunk trailer");
            return -1;
        }
        if (chunk_sz == 0) {
            break;
        }

        uint64_t rem = (uint64_t)chunk_sz;
        if (dr.pos < dr.len && rem > 0) {
            size_t avail = dr.len - dr.pos;
            size_t take = (rem < (uint64_t)avail) ? (size_t)rem : avail;
            if (write_file_chunk(fp, dr.buf + dr.pos, take, err_out, err_sz) < 0) {
                free(io_buf);
                return -1;
            }
            dr.pos += take;
            rem -= (uint64_t)take;
            dr.downloaded += (uint64_t)take;
            if (cb && cb(dr.downloaded, 0, ud) != 0) {
                free(io_buf);
                snprintf(err_out, err_sz, "Cancelled");
                return -2;
            }
        }

        while (rem > 0) {
            size_t want = (rem < DL_CHUNK_BUF) ? (size_t)rem : DL_CHUNK_BUF;
            int ab = 0;
            ssize_t n = recv_poll_cancel(fd, io_buf, want, cb, dr.downloaded, 0, ud, &ab);
            if (n == -2 || ab) {
                free(io_buf);
                snprintf(err_out, err_sz, "Cancelled");
                return -2;
            }
            if (n < 0) {
                free(io_buf);
                snprintf(err_out, err_sz, "recv() failed: %s", strerror(errno));
                return -1;
            }
            if (n == 0) {
                free(io_buf);
                snprintf(err_out, err_sz, "Unexpected EOF in chunk");
                return -1;
            }
            if (write_file_chunk(fp, io_buf, (size_t)n, err_out, err_sz) < 0) {
                free(io_buf);
                return -1;
            }
            rem -= (uint64_t)n;
            dr.downloaded += (uint64_t)n;
            if (cb && cb(dr.downloaded, 0, ud) != 0) {
                free(io_buf);
                snprintf(err_out, err_sz, "Cancelled");
                return -2;
            }
        }

        lrc = dsr_read_line(&dr, line, sizeof(line), err_out, err_sz);
        if (lrc < 0) {
            free(io_buf);
            return lrc;
        }
        if (line[0] != '\0') {
            free(io_buf);
            snprintf(err_out, err_sz, "Malformed chunk terminator");
            return -1;
        }
    }

    free(io_buf);
    return 0;
}

static int stream_to_file_len_or_eof(int fd, const uint8_t *pre, size_t pre_len,
                                     int has_len, uint64_t content_len,
                                     uint64_t resume_offset, FILE *fp,
                                     HttpProgressFn cb, void *ud,
                                     char *err_out, size_t err_sz)
{
    uint8_t *io_buf = (uint8_t *)malloc(DL_CHUNK_BUF);
    if (!io_buf) {
        snprintf(err_out, err_sz, "Out of memory");
        return -1;
    }

    uint64_t total_hint = has_len ? (resume_offset + content_len) : 0;
    uint64_t downloaded = 0;

    if (cb && cb(resume_offset, total_hint, ud) != 0) {
        free(io_buf);
        snprintf(err_out, err_sz, "Cancelled");
        return -2;
    }

    if (pre_len > 0) {
        size_t take = pre_len;
        if (has_len && (uint64_t)take > content_len) {
            take = (size_t)content_len;
        }
        if (write_file_chunk(fp, pre, take, err_out, err_sz) < 0) {
            free(io_buf);
            return -1;
        }
        downloaded += (uint64_t)take;
        if (cb && cb(resume_offset + downloaded, total_hint, ud) != 0) {
            free(io_buf);
            snprintf(err_out, err_sz, "Cancelled");
            return -2;
        }
    }

    while (!has_len || downloaded < content_len) {
        size_t want = DL_CHUNK_BUF;
        if (has_len) {
            uint64_t rem = content_len - downloaded;
            if (rem < want) want = (size_t)rem;
        }
        int ab = 0;
        ssize_t n = recv_poll_cancel(fd, io_buf, want, cb, resume_offset + downloaded, total_hint, ud, &ab);
        if (n == -2 || ab) {
            free(io_buf);
            snprintf(err_out, err_sz, "Cancelled");
            return -2;
        }
        if (n < 0) {
            free(io_buf);
            snprintf(err_out, err_sz, "recv() failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            if (has_len && downloaded < content_len) {
                free(io_buf);
                snprintf(err_out, err_sz, "Unexpected EOF (%llu/%llu)",
                         (unsigned long long)(resume_offset + downloaded),
                         (unsigned long long)(resume_offset + content_len));
                return -1;
            }
            break;
        }
        if (write_file_chunk(fp, io_buf, (size_t)n, err_out, err_sz) < 0) {
            free(io_buf);
            return -1;
        }
        downloaded += (uint64_t)n;
        if (cb && cb(resume_offset + downloaded, total_hint, ud) != 0) {
            free(io_buf);
            snprintf(err_out, err_sz, "Cancelled");
            return -2;
        }
    }

    free(io_buf);
    return 0;
}

int http_download_file(const char *url, const char *bearer_token,
                       const char *dst_path,
                       HttpProgressFn progress_cb, void *userdata,
                       int *http_status_out, char *err_out, size_t err_sz)
{
    char cur_url[2304];
    char fallback_err[128];
    char *ebuf = (err_out && err_sz > 0) ? err_out : fallback_err;
    size_t esz = (err_out && err_sz > 0) ? err_sz : sizeof(fallback_err);

    ebuf[0] = '\0';
    if (http_status_out) *http_status_out = 0;

    if (!url || !url[0] || !dst_path || !dst_path[0]) {
        snprintf(ebuf, esz, "Invalid URL or destination path");
        return -1;
    }

    uint64_t existing_bytes = 0;
    {
        struct stat st;
        if (stat(dst_path, &st) == 0 && st.st_size > 0) {
            existing_bytes = (uint64_t)st.st_size;
        }
    }

    snprintf(cur_url, sizeof(cur_url), "%s", url);

    int range_retried = 0;
    for (int hop = 0; hop <= HTTP_MAX_REDIRECTS + 1; hop++) {
        ParsedUrl pu;
        ParsedHeaders ph;
        int fd = -1;
        uint8_t *hdr_buf = NULL;
        size_t hdr_len = 0;
        size_t hdr_end = 0;
        size_t sep_len = 0;

        if (parse_url(cur_url, &pu, ebuf, esz) < 0) {
            return -1;
        }

        memset(&ph, 0, sizeof(ph));
        if (open_http_response("GET", &pu, bearer_token, NULL, NULL, existing_bytes,
                               &fd, &hdr_buf, &hdr_len, &hdr_end, &sep_len,
                               &ph, ebuf, esz) < 0) {
            return -1;
        }

        if (http_status_out) *http_status_out = ph.status;

        if ((ph.status == 301 || ph.status == 302 ||
             ph.status == 307 || ph.status == 308) &&
            ph.location[0] != '\0' && hop < HTTP_MAX_REDIRECTS) {
            char next_url[2304];
            free(hdr_buf);
            close(fd);
            if (build_redirect_url(&pu, ph.location, next_url, sizeof(next_url)) < 0) {
                snprintf(ebuf, esz, "Redirect URL too long");
                return -1;
            }
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            continue;
        }

        if (ph.status == 416 && existing_bytes > 0 && !range_retried) {
            free(hdr_buf);
            close(fd);
            unlink(dst_path);
            existing_bytes = 0;
            range_retried = 1;
            continue;
        }

        int is_resume = (ph.status == 206 && existing_bytes > 0);
        if (ph.status != 200 && !is_resume) {
            free(hdr_buf);
            close(fd);
            snprintf(ebuf, esz, "HTTP %d", ph.status);
            return -1;
        }

        FILE *fp = fopen(dst_path, is_resume ? "ab" : "wb");
        if (!fp) {
            int saved_err = errno;
            free(hdr_buf);
            close(fd);
            if (saved_err == ENOSPC) {
                snprintf(ebuf, esz, "SD卡空间不足");
            } else {
                snprintf(ebuf, esz, "fopen failed: %s", strerror(saved_err));
            }
            return -1;
        }

        int rc;
        size_t body_off = hdr_end + sep_len;
        if (ph.is_chunked) {
            rc = stream_to_file_chunked(fd, hdr_buf, hdr_len, body_off, fp,
                                        progress_cb, userdata, ebuf, esz);
        } else {
            const uint8_t *pre = (body_off < hdr_len) ? (hdr_buf + body_off) : NULL;
            size_t pre_len = (body_off < hdr_len) ? (hdr_len - body_off) : 0;
            rc = stream_to_file_len_or_eof(fd, pre, pre_len,
                                           ph.has_content_length, ph.content_length,
                                           is_resume ? existing_bytes : 0,
                                           fp, progress_cb, userdata, ebuf, esz);
        }

        free(hdr_buf);
        close(fd);

        if (rc == 0) {
            if (fflush(fp) != 0) {
                if (errno == ENOSPC) snprintf(ebuf, esz, "SD卡空间不足");
                else snprintf(ebuf, esz, "fflush failed: %s", strerror(errno));
                rc = -1;
            }
        }
        if (fclose(fp) != 0 && rc == 0) {
            if (errno == ENOSPC) snprintf(ebuf, esz, "SD卡空间不足");
            else snprintf(ebuf, esz, "fclose failed: %s", strerror(errno));
            rc = -1;
        }

        /* On explicit cancel (-2), delete partial file; on network error (-1), keep .part for Range resume */
        if (rc == -2) {
            unlink(dst_path);
        }
        return rc;
    }

    snprintf(ebuf, esz, "Too many redirects");
    return -1;
}

void http_response_free(HttpResponse *r)
{
    if (!r) {
        return;
    }
    free(r->body);
    r->body = NULL;
    r->len = 0;
    r->status = 0;
}

void http_url_encode(const char *src, char *dst, size_t dst_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t di = 0;

    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }

    for (size_t si = 0; src[si] != '\0'; si++) {
        unsigned char c = (unsigned char)src[si];
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            if (di + 1 >= dst_sz) {
                break;
            }
            dst[di++] = (char)c;
        } else {
            if (di + 3 >= dst_sz) {
                break;
            }
            dst[di++] = '%';
            dst[di++] = hex[(c >> 4) & 0x0F];
            dst[di++] = hex[c & 0x0F];
        }
    }
    dst[di] = '\0';
}
