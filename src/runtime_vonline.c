/* Local virtual-online runtime shim (DCP_VIRTUAL_ONLINE overrides launcher settings).
 *
 * When disabled, runtime_vonline_resolve() returns 0 and the console stays
 * strictly offline via runtime_services.c + runtime_offline.c.
 *
 * When enabled, presents a signed-in local PSN user + connected NetCtl + real loopback-only
 * libSceNet sockets (DNS and non-loopback connect/sendto targets are rewritten to 127.0.0.1)
 * so DS2 can talk to a local FRPG2 mock server for ambient online features (messages, etc.). */
#define _GNU_SOURCE
#include "runtime.h"
#include "guest_exec.h"
#include "vonline_crypto.h"
#include "vonline_server.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET HostSocket;
#define HOST_INVALID_SOCKET INVALID_SOCKET
#define host_close_socket closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int HostSocket;
#define HOST_INVALID_SOCKET (-1)
#define host_close_socket close
#endif

static int vonline_checked = 0;
static int vonline_on = 0;
static uint16_t vonline_login_port = 0;

void runtime_vonline_configure(int enabled, const char *user_dir) {
    const char *env = getenv("DCP_VIRTUAL_ONLINE");
    if (env && *env) {
        vonline_on = (strcmp(env, "0") != 0 && strcmp(env, "off") != 0 && strcmp(env, "false") != 0);
    } else {
        vonline_on = enabled ? 1 : 0;
    }
    vonline_checked = 1;
    if (vonline_on) {
        puts("VOnline: enabled (127.0.0.1 loopback only; no external traffic)");
        const char *ext_pem = getenv("DCP_VIRTUAL_ONLINE_PUBKEY");
        if (!ext_pem || !*ext_pem) {
            if (vonline_server_start(user_dir, &vonline_login_port) != 0) {
                fprintf(stderr, "VOnline: embedded server failed to start; falling back to offline\n");
                vonline_on = 0;
            }
        }
    }
}

int runtime_vonline_enabled(void) {
    if (!vonline_checked) {
        const char *v = getenv("DCP_VIRTUAL_ONLINE");
        vonline_on = (v && *v && strcmp(v, "0") != 0);
        vonline_checked = 1;
        if (vonline_on) puts("VOnline: enabled (DCP_VIRTUAL_ONLINE=1; all traffic confined to 127.0.0.1)");
    }
    return vonline_on;
}

/* In-memory RSA public key PEM replacement: uses embedded server key by default,
 * or DCP_VIRTUAL_ONLINE_PUBKEY=<path> when testing with an external server. */
void runtime_vonline_patch_image(uint8_t *image, size_t size) {
    if (!runtime_vonline_enabled()) return;
    char pem[1024];
    size_t pem_len = 0;
    const char *pem_path = getenv("DCP_VIRTUAL_ONLINE_PUBKEY");
    if (pem_path && *pem_path) {
        FILE *f = fopen(pem_path, "rb");
        if (!f) {
            fprintf(stderr, "VOnline: cannot open DCP_VIRTUAL_ONLINE_PUBKEY '%s'\n", pem_path);
            return;
        }
        char raw_pem[1024];
        size_t raw_len = fread(raw_pem, 1, sizeof(raw_pem) - 1, f);
        fclose(f);
        for (size_t i = 0; i < raw_len; ++i) {
            if (raw_pem[i] != '\r') pem[pem_len++] = raw_pem[i];
        }
        pem[pem_len] = '\0';
    } else {
        const char *builtin = vonline_rsa_pubkey_pem();
        pem_len = strlen(builtin);
        if (pem_len >= sizeof(pem)) return;
        memcpy(pem, builtin, pem_len + 1);
    }

    const char *begin_tag = "-----BEGIN RSA PUBLIC KEY-----";
    const char *end_tag = "-----END RSA PUBLIC KEY-----";
    size_t begin_len = strlen(begin_tag);
    size_t end_len = strlen(end_tag);
    size_t patched = 0;
    for (size_t off = 0; off + begin_len < size; ++off) {
        if (image[off] == '-' && memcmp(image + off, begin_tag, begin_len) == 0) {
            /* Find matching END tag within 1024 bytes. */
            size_t scan_end = off + 1024 < size ? off + 1024 : size;
            size_t orig_end = 0;
            for (size_t j = off + begin_len; j + end_len <= scan_end; ++j) {
                if (image[j] == '-' && memcmp(image + j, end_tag, end_len) == 0) {
                    orig_end = j + end_len;
                    while (orig_end < scan_end && (image[orig_end] == '\r' || image[orig_end] == '\n'))
                        ++orig_end;
                    break;
                }
            }
            if (!orig_end) continue;
            size_t slot_len = orig_end - off;
            if (pem_len > slot_len) {
                fprintf(stderr, "VOnline: replacement PEM (%zu B) > original slot (%zu B) at 0x%zx\n",
                        pem_len, slot_len, off);
                continue;
            }
            memset(image + off, 0, slot_len);
            memcpy(image + off, pem, pem_len);
            printf("VOnline: patched RSA public key at image+0x%zx (%zu -> %zu bytes)\n",
                   off, slot_len, pem_len);
            ++patched;
            off = orig_end;
        }
    }
    if (!patched) fprintf(stderr, "VOnline: warning: no RSA public key PEM found in boot image\n");
}

/* ---- PS4 Net constants & structs ---- */
#define ORBIS_NET_ERROR_BASE      ((int32_t)0x80410100)
#define ORBIS_NET_EBADF           9
#define ORBIS_NET_EACCES          13
#define ORBIS_NET_EINVAL          22
#define ORBIS_NET_EMFILE          24
#define ORBIS_NET_EAGAIN          35
#define ORBIS_NET_EINPROGRESS     36
#define ORBIS_NET_EALREADY        37
#define ORBIS_NET_ENOTSOCK        38
#define ORBIS_NET_EMSGSIZE        40
#define ORBIS_NET_EADDRINUSE      48
#define ORBIS_NET_EADDRNOTAVAIL   49
#define ORBIS_NET_ENETUNREACH     51
#define ORBIS_NET_ECONNABORTED    53
#define ORBIS_NET_ECONNRESET      54
#define ORBIS_NET_ENOBUFS         55
#define ORBIS_NET_EISCONN         56
#define ORBIS_NET_ENOTCONN        57
#define ORBIS_NET_ETIMEDOUT       60
#define ORBIS_NET_ECONNREFUSED    61

#define ORBIS_NET_SOL_SOCKET      0xffff
#define ORBIS_NET_SO_REUSEADDR    0x0004
#define ORBIS_NET_SO_BROADCAST    0x0020
#define ORBIS_NET_SO_LINGER       0x0080
#define ORBIS_NET_SO_SNDBUF       0x1001
#define ORBIS_NET_SO_RCVBUF       0x1002
#define ORBIS_NET_SO_SNDTIMEO     0x1005
#define ORBIS_NET_SO_RCVTIMEO     0x1006
#define ORBIS_NET_SO_ERROR        0x1007
#define ORBIS_NET_SO_NBIO         0x1200

#define ORBIS_NET_EPOLL_CTL_ADD   1
#define ORBIS_NET_EPOLL_CTL_MOD   2
#define ORBIS_NET_EPOLL_CTL_DEL   3
#define ORBIS_NET_EPOLLIN         0x00000001u
#define ORBIS_NET_EPOLLOUT        0x00000002u
#define ORBIS_NET_EPOLLERR        0x00000008u
#define ORBIS_NET_EPOLLHUP        0x00000010u

typedef struct {
    uint8_t sin_len;
    uint8_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    char sin_zero[8];
} OrbisNetSockaddrIn;

typedef struct {
    uint32_t events;
    uint32_t reserved;
    uint32_t system[4];
    union {
        void *ptr;
        int32_t fd;
        uint32_t u32;
        uint64_t u64;
    } data;
} OrbisNetEpollEvent;

static __thread int32_t tls_net_errno = 0;

static int32_t map_host_err(int err) {
#ifdef _WIN32
    switch (err) {
    case 0: return 0;
    case WSAEWOULDBLOCK: return ORBIS_NET_EAGAIN;
    case WSAEINPROGRESS: return ORBIS_NET_EINPROGRESS;
    case WSAEALREADY: return ORBIS_NET_EALREADY;
    case WSAEBADF: return ORBIS_NET_EBADF;
    case WSAEINVAL: return ORBIS_NET_EINVAL;
    case WSAEMFILE: return ORBIS_NET_EMFILE;
    case WSAENOTSOCK: return ORBIS_NET_ENOTSOCK;
    case WSAEMSGSIZE: return ORBIS_NET_EMSGSIZE;
    case WSAEADDRINUSE: return ORBIS_NET_EADDRINUSE;
    case WSAEADDRNOTAVAIL: return ORBIS_NET_EADDRNOTAVAIL;
    case WSAENETUNREACH: return ORBIS_NET_ENETUNREACH;
    case WSAECONNABORTED: return ORBIS_NET_ECONNABORTED;
    case WSAECONNRESET: return ORBIS_NET_ECONNRESET;
    case WSAENOBUFS: return ORBIS_NET_ENOBUFS;
    case WSAEISCONN: return ORBIS_NET_EISCONN;
    case WSAENOTCONN: return ORBIS_NET_ENOTCONN;
    case WSAETIMEDOUT: return ORBIS_NET_ETIMEDOUT;
    case WSAECONNREFUSED: return ORBIS_NET_ECONNREFUSED;
    default: return ORBIS_NET_EINVAL;
    }
#else
    switch (err) {
    case 0: return 0;
    case EAGAIN: return ORBIS_NET_EAGAIN;
    case EINPROGRESS: return ORBIS_NET_EINPROGRESS;
    case EALREADY: return ORBIS_NET_EALREADY;
    case EBADF: return ORBIS_NET_EBADF;
    case EINVAL: return ORBIS_NET_EINVAL;
    case EMFILE: return ORBIS_NET_EMFILE;
    case ENOTSOCK: return ORBIS_NET_ENOTSOCK;
    case EMSGSIZE: return ORBIS_NET_EMSGSIZE;
    case EADDRINUSE: return ORBIS_NET_EADDRINUSE;
    case EADDRNOTAVAIL: return ORBIS_NET_EADDRNOTAVAIL;
    case ENETUNREACH: return ORBIS_NET_ENETUNREACH;
    case ECONNABORTED: return ORBIS_NET_ECONNABORTED;
    case ECONNRESET: return ORBIS_NET_ECONNRESET;
    case ENOBUFS: return ORBIS_NET_ENOBUFS;
    case EISCONN: return ORBIS_NET_EISCONN;
    case ENOTCONN: return ORBIS_NET_ENOTCONN;
    case ETIMEDOUT: return ORBIS_NET_ETIMEDOUT;
    case ECONNREFUSED: return ORBIS_NET_ECONNREFUSED;
    default: return ORBIS_NET_EINVAL;
    }
#endif
}

static int last_host_err(void) {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

static int32_t net_fail(int32_t orbis_err) {
    tls_net_errno = orbis_err;
    return ORBIS_NET_ERROR_BASE | orbis_err;
}

static int32_t net_fail_host(void) {
    return net_fail(map_host_err(last_host_err()));
}

/* ---- Socket & Epoll tables ---- */
#define MAX_SOCKETS 256
#define MAX_EPOLLS 32
#define MAX_EPOLL_ITEMS 64

typedef struct {
    int in_use;
    HostSocket sock;
    int type;
    int nonblock;
    int connecting;
    char name[32];
} VSocket;

typedef struct {
    int sid;
    OrbisNetEpollEvent ev;
} VEpollItem;

typedef struct {
    int in_use;
    int aborted;
    int count;
    VEpollItem items[MAX_EPOLL_ITEMS];
} VEpoll;

static pthread_mutex_t net_lock = PTHREAD_MUTEX_INITIALIZER;
static VSocket sockets[MAX_SOCKETS];
static VEpoll epolls[MAX_EPOLLS];
#ifdef _WIN32
static int wsa_ready = 0;
#endif

static void ensure_wsa(void) {
#ifdef _WIN32
    pthread_mutex_lock(&net_lock);
    if (!wsa_ready) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) wsa_ready = 1;
    }
    pthread_mutex_unlock(&net_lock);
#endif
}

static HostSocket get_host_sock(int sid, int *nonblock_out) {
    if (sid < 1 || sid >= MAX_SOCKETS) return HOST_INVALID_SOCKET;
    pthread_mutex_lock(&net_lock);
    HostSocket s = sockets[sid].in_use ? sockets[sid].sock : HOST_INVALID_SOCKET;
    if (nonblock_out) *nonblock_out = sockets[sid].nonblock;
    pthread_mutex_unlock(&net_lock);
    return s;
}

static void orbis_to_host_addr(const OrbisNetSockaddrIn *in, struct sockaddr_in *out, int force_loopback, const char *op) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = in->sin_port;
    uint32_t orig_ip = in->sin_addr;
    if (force_loopback && orig_ip != 0 && orig_ip != htonl(INADDR_LOOPBACK)) {
        char buf[32] = "";
        inet_ntop(AF_INET, &orig_ip, buf, sizeof(buf));
        printf("VOnline: %s redirecting %s:%u -> 127.0.0.1:%u\n",
               op, buf, (unsigned)ntohs(in->sin_port), (unsigned)ntohs(in->sin_port));
        out->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    } else {
        out->sin_addr.s_addr = orig_ip;
    }
}

static void host_to_orbis_addr(const struct sockaddr_in *in, OrbisNetSockaddrIn *out) {
    memset(out, 0, sizeof(*out));
    out->sin_len = sizeof(*out);
    out->sin_family = 2; /* AF_INET */
    out->sin_port = in->sin_port;
    out->sin_addr = in->sin_addr.s_addr;
}

/* ---- libSceNet ---- */
static ABI int32_t vo_net_init(void) {
    ensure_wsa();
    puts("VOnline: sceNetInit -> 0");
    return 0;
}
static ABI int32_t vo_net_term(void) { return 0; }
static ABI int32_t *vo_net_errno_loc(void) { return &tls_net_errno; }

static ABI int32_t vo_net_socket(const char *name, int family, int type, int protocol) {
    ensure_wsa();
    int host_fam = (family == 2) ? AF_INET : family;
    int host_type = (type == 1) ? SOCK_STREAM : (type == 2) ? SOCK_DGRAM : type;
    HostSocket s = socket(host_fam, host_type, protocol);
    if (s == HOST_INVALID_SOCKET) return net_fail_host();
    pthread_mutex_lock(&net_lock);
    int sid = -1;
    for (int i = 1; i < MAX_SOCKETS; ++i) {
        if (!sockets[i].in_use) {
            sockets[i].in_use = 1;
            sockets[i].sock = s;
            sockets[i].type = host_type;
            sockets[i].nonblock = 0;
            sockets[i].connecting = 0;
            snprintf(sockets[i].name, sizeof(sockets[i].name), "%s", name ? name : "");
            sid = i;
            break;
        }
    }
    pthread_mutex_unlock(&net_lock);
    if (sid < 0) {
        host_close_socket(s);
        return net_fail(ORBIS_NET_EMFILE);
    }
    printf("VOnline: sceNetSocket('%s', fam=%d, type=%d, proto=%d) -> sid=%d\n",
           name ? name : "", family, type, protocol, sid);
    return sid;
}

static ABI int32_t vo_net_socket_close(int sid) {
    if (sid < 1 || sid >= MAX_SOCKETS) return net_fail(ORBIS_NET_EBADF);
    pthread_mutex_lock(&net_lock);
    if (!sockets[sid].in_use) {
        pthread_mutex_unlock(&net_lock);
        return net_fail(ORBIS_NET_EBADF);
    }
    HostSocket s = sockets[sid].sock;
    sockets[sid].in_use = 0;
    sockets[sid].sock = HOST_INVALID_SOCKET;
    /* Remove from all epolls. */
    for (int e = 1; e < MAX_EPOLLS; ++e) {
        if (!epolls[e].in_use) continue;
        for (int j = 0; j < epolls[e].count; ) {
            if (epolls[e].items[j].sid == sid) {
                epolls[e].items[j] = epolls[e].items[--epolls[e].count];
            } else {
                ++j;
            }
        }
    }
    pthread_mutex_unlock(&net_lock);
    host_close_socket(s);
    return 0;
}

static ABI int32_t vo_net_socket_abort(int sid, int flags) {
    (void)flags;
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
    return 0;
}

static ABI int32_t vo_net_connect(int sid, const OrbisNetSockaddrIn *addr, uint32_t addrlen) {
    if (!addr || addrlen < sizeof(*addr)) return net_fail(ORBIS_NET_EINVAL);
    int nb = 0;
    HostSocket s = get_host_sock(sid, &nb);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    struct sockaddr_in dst;
    orbis_to_host_addr(addr, &dst, 1, "connect");
    if (ntohs(dst.sin_port) == 50041 && vonline_login_port != 0) {
        dst.sin_port = htons(vonline_login_port);
    }
    printf("VOnline: sceNetConnect(sid=%d, 127.0.0.1:%u, nb=%d)\n",
           sid, (unsigned)ntohs(dst.sin_port), nb);
    int r = connect(s, (const struct sockaddr *)&dst, sizeof(dst));
    if (r == 0) return 0;
    int herr = last_host_err();
#ifdef _WIN32
    if (herr == WSAEWOULDBLOCK || herr == WSAEINPROGRESS) {
        pthread_mutex_lock(&net_lock);
        if (sockets[sid].in_use) sockets[sid].connecting = 1;
        pthread_mutex_unlock(&net_lock);
        return net_fail(ORBIS_NET_EINPROGRESS);
    }
#else
    if (herr == EINPROGRESS) {
        pthread_mutex_lock(&net_lock);
        if (sockets[sid].in_use) sockets[sid].connecting = 1;
        pthread_mutex_unlock(&net_lock);
        return net_fail(ORBIS_NET_EINPROGRESS);
    }
#endif
    printf("VOnline: sceNetConnect(sid=%d) failed host_err=%d\n", sid, herr);
    return net_fail(map_host_err(herr));
}

static ABI int32_t vo_net_bind(int sid, const OrbisNetSockaddrIn *addr, uint32_t addrlen) {
    if (!addr || addrlen < sizeof(*addr)) return net_fail(ORBIS_NET_EINVAL);
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    struct sockaddr_in local;
    orbis_to_host_addr(addr, &local, 0, "bind");
    if (bind(s, (const struct sockaddr *)&local, sizeof(local)) != 0) return net_fail_host();
    return 0;
}

static ABI int32_t vo_net_listen(int sid, int backlog) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    if (listen(s, backlog) != 0) return net_fail_host();
    return 0;
}

static ABI int32_t vo_net_accept(int sid, OrbisNetSockaddrIn *addr, uint32_t *addrlen) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    struct sockaddr_in peer;
    socklen_t peerlen = sizeof(peer);
    HostSocket cs = accept(s, (struct sockaddr *)&peer, &peerlen);
    if (cs == HOST_INVALID_SOCKET) return net_fail_host();
    pthread_mutex_lock(&net_lock);
    int csid = -1;
    for (int i = 1; i < MAX_SOCKETS; ++i) {
        if (!sockets[i].in_use) {
            sockets[i].in_use = 1;
            sockets[i].sock = cs;
            sockets[i].type = SOCK_STREAM;
            sockets[i].nonblock = 0;
            sockets[i].connecting = 0;
            snprintf(sockets[i].name, sizeof(sockets[i].name), "accepted");
            csid = i;
            break;
        }
    }
    pthread_mutex_unlock(&net_lock);
    if (csid < 0) {
        host_close_socket(cs);
        return net_fail(ORBIS_NET_EMFILE);
    }
    if (addr && addrlen && *addrlen >= sizeof(*addr)) {
        host_to_orbis_addr(&peer, addr);
        *addrlen = sizeof(*addr);
    }
    return csid;
}

static ABI int32_t vo_net_send(int sid, const void *buf, size_t len, int flags) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    (void)flags;
    int r = (int)send(s, (const char *)buf, (int)len, 0);
    if (r < 0) return net_fail_host();
    return r;
}

static ABI int32_t vo_net_sendto(int sid, const void *buf, size_t len, int flags,
                                 const OrbisNetSockaddrIn *addr, uint32_t addrlen) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    (void)flags;
    if (!addr || addrlen < sizeof(*addr)) return vo_net_send(sid, buf, len, flags);
    struct sockaddr_in dst;
    orbis_to_host_addr(addr, &dst, 1, "sendto");
    int r = (int)sendto(s, (const char *)buf, (int)len, 0, (const struct sockaddr *)&dst, sizeof(dst));
    if (r < 0) return net_fail_host();
    return r;
}

static ABI int32_t vo_net_recv(int sid, void *buf, size_t len, int flags) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    int hflags = (flags & 0x2) ? MSG_PEEK : 0;
    int r = (int)recv(s, (char *)buf, (int)len, hflags);
    if (r < 0) return net_fail_host();
    return r;
}

static ABI int32_t vo_net_recvfrom(int sid, void *buf, size_t len, int flags,
                                   OrbisNetSockaddrIn *addr, uint32_t *addrlen) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    int hflags = (flags & 0x2) ? MSG_PEEK : 0;
    struct sockaddr_in peer;
    socklen_t peerlen = sizeof(peer);
    int r = (int)recvfrom(s, (char *)buf, (int)len, hflags,
                          addr ? (struct sockaddr *)&peer : NULL,
                          addr ? &peerlen : NULL);
    if (r < 0) return net_fail_host();
    if (addr && addrlen && *addrlen >= sizeof(*addr)) {
        host_to_orbis_addr(&peer, addr);
        *addrlen = sizeof(*addr);
    }
    return r;
}

static ABI int32_t vo_net_shutdown(int sid, int how) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    if (shutdown(s, how) != 0) return net_fail_host();
    return 0;
}

static ABI int32_t vo_net_getsockname(int sid, OrbisNetSockaddrIn *addr, uint32_t *addrlen) {
    if (!addr || !addrlen || *addrlen < sizeof(*addr)) return net_fail(ORBIS_NET_EINVAL);
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    struct sockaddr_in local;
    socklen_t loclen = sizeof(local);
    if (getsockname(s, (struct sockaddr *)&local, &loclen) != 0) return net_fail_host();
    host_to_orbis_addr(&local, addr);
    *addrlen = sizeof(*addr);
    return 0;
}

static ABI int32_t vo_net_setsockopt(int sid, int level, int optname, const void *optval, uint32_t optlen) {
    HostSocket s = get_host_sock(sid, NULL);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    if (level == ORBIS_NET_SOL_SOCKET) {
        if (optname == ORBIS_NET_SO_NBIO && optval && optlen >= 4) {
            int nb = 0;
            memcpy(&nb, optval, 4);
#ifdef _WIN32
            u_long mode = nb ? 1 : 0;
            if (ioctlsocket(s, FIONBIO, &mode) != 0) return net_fail_host();
#else
            int fl = fcntl(s, F_GETFL, 0);
            if (fcntl(s, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK)) != 0) return net_fail_host();
#endif
            pthread_mutex_lock(&net_lock);
            if (sockets[sid].in_use) sockets[sid].nonblock = nb ? 1 : 0;
            pthread_mutex_unlock(&net_lock);
            return 0;
        }
        int hopt = -1;
        switch (optname) {
        case ORBIS_NET_SO_REUSEADDR: hopt = SO_REUSEADDR; break;
        case ORBIS_NET_SO_BROADCAST: hopt = SO_BROADCAST; break;
        case ORBIS_NET_SO_LINGER:    hopt = SO_LINGER; break;
        case ORBIS_NET_SO_SNDBUF:    hopt = SO_SNDBUF; break;
        case ORBIS_NET_SO_RCVBUF:    hopt = SO_RCVBUF; break;
        default: return 0; /* ignore PS4-specific options (SO_NAME, SO_USECRYPTO, etc.) */
        }
        if (setsockopt(s, SOL_SOCKET, hopt, (const char *)optval, (int)optlen) != 0) return net_fail_host();
        return 0;
    }
    if (level == IPPROTO_TCP && optname == 1) {
        if (setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)optval, (int)optlen) != 0) return net_fail_host();
        return 0;
    }
    return 0;
}

static ABI int32_t vo_net_getsockopt(int sid, int level, int optname, void *optval, uint32_t *optlen) {
    int nb = 0;
    HostSocket s = get_host_sock(sid, &nb);
    if (s == HOST_INVALID_SOCKET) return net_fail(ORBIS_NET_EBADF);
    if (!optval || !optlen) return net_fail(ORBIS_NET_EINVAL);
    if (level == ORBIS_NET_SOL_SOCKET) {
        if (optname == ORBIS_NET_SO_NBIO && *optlen >= 4) {
            memcpy(optval, &nb, 4);
            *optlen = 4;
            return 0;
        }
        if (optname == ORBIS_NET_SO_ERROR && *optlen >= 4) {
            int herr = 0;
            socklen_t hlen = sizeof(herr);
            getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&herr, &hlen);
            int32_t oerr = map_host_err(herr);
            memcpy(optval, &oerr, 4);
            *optlen = 4;
            return 0;
        }
    }
    memset(optval, 0, *optlen);
    return 0;
}

static ABI int32_t vo_net_epoll_create(const char *name, int flags) {
    (void)name; (void)flags;
    pthread_mutex_lock(&net_lock);
    int eid = -1;
    for (int i = 1; i < MAX_EPOLLS; ++i) {
        if (!epolls[i].in_use) {
            epolls[i].in_use = 1;
            epolls[i].aborted = 0;
            epolls[i].count = 0;
            eid = i;
            break;
        }
    }
    pthread_mutex_unlock(&net_lock);
    return eid < 0 ? net_fail(ORBIS_NET_EMFILE) : eid;
}

static ABI int32_t vo_net_epoll_destroy(int eid) {
    if (eid < 1 || eid >= MAX_EPOLLS) return net_fail(ORBIS_NET_EBADF);
    pthread_mutex_lock(&net_lock);
    epolls[eid].in_use = 0;
    epolls[eid].count = 0;
    pthread_mutex_unlock(&net_lock);
    return 0;
}

static ABI int32_t vo_net_epoll_abort(int eid, int flags) {
    (void)flags;
    if (eid < 1 || eid >= MAX_EPOLLS) return net_fail(ORBIS_NET_EBADF);
    pthread_mutex_lock(&net_lock);
    if (epolls[eid].in_use) epolls[eid].aborted = 1;
    pthread_mutex_unlock(&net_lock);
    return 0;
}

static ABI int32_t vo_net_epoll_control(int eid, int op, int sid, const OrbisNetEpollEvent *ev) {
    if (eid < 1 || eid >= MAX_EPOLLS) return net_fail(ORBIS_NET_EBADF);
    pthread_mutex_lock(&net_lock);
    if (!epolls[eid].in_use) {
        pthread_mutex_unlock(&net_lock);
        return net_fail(ORBIS_NET_EBADF);
    }
    VEpoll *ep = &epolls[eid];
    int idx = -1;
    for (int i = 0; i < ep->count; ++i) {
        if (ep->items[i].sid == sid) { idx = i; break; }
    }
    if (op == ORBIS_NET_EPOLL_CTL_ADD) {
        if (!ev) { pthread_mutex_unlock(&net_lock); return net_fail(ORBIS_NET_EINVAL); }
        if (idx >= 0) {
            ep->items[idx].ev = *ev;
        } else if (ep->count < MAX_EPOLL_ITEMS) {
            ep->items[ep->count].sid = sid;
            ep->items[ep->count].ev = *ev;
            ++ep->count;
        }
    } else if (op == ORBIS_NET_EPOLL_CTL_MOD) {
        if (!ev || idx < 0) { pthread_mutex_unlock(&net_lock); return net_fail(ORBIS_NET_EINVAL); }
        ep->items[idx].ev = *ev;
    } else if (op == ORBIS_NET_EPOLL_CTL_DEL) {
        if (idx >= 0) ep->items[idx] = ep->items[--ep->count];
    }
    pthread_mutex_unlock(&net_lock);
    return 0;
}

static ABI int32_t vo_net_epoll_wait(int eid, OrbisNetEpollEvent *events, int maxevents, int timeout_us) {
    if (eid < 1 || eid >= MAX_EPOLLS || !events || maxevents <= 0) return net_fail(ORBIS_NET_EINVAL);
    int64_t remaining_us = timeout_us; /* < 0 means infinite */
    for (;;) {
        VEpollItem snap[MAX_EPOLL_ITEMS];
        HostSocket hsocks[MAX_EPOLL_ITEMS];
        int n = 0;
        pthread_mutex_lock(&net_lock);
        if (!epolls[eid].in_use) {
            pthread_mutex_unlock(&net_lock);
            return net_fail(ORBIS_NET_EBADF);
        }
        if (epolls[eid].aborted) {
            epolls[eid].aborted = 0;
            pthread_mutex_unlock(&net_lock);
            return 0;
        }
        for (int i = 0; i < epolls[eid].count && i < MAX_EPOLL_ITEMS; ++i) {
            int sid = epolls[eid].items[i].sid;
            if (sid >= 1 && sid < MAX_SOCKETS && sockets[sid].in_use) {
                snap[n] = epolls[eid].items[i];
                hsocks[n] = sockets[sid].sock;
                ++n;
            }
        }
        pthread_mutex_unlock(&net_lock);

        int64_t slice_us = remaining_us;
        if (slice_us < 0 || slice_us > 50000) slice_us = 50000;

        if (n == 0) {
            if (slice_us > 0) {
#ifdef _WIN32
                compat_sleep_ns((uint64_t)slice_us * 1000);
#else
                usleep((useconds_t)slice_us);
#endif
            }
            if (remaining_us >= 0) {
                remaining_us -= slice_us;
                if (remaining_us <= 0) return 0;
            }
            continue;
        }

        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds); FD_ZERO(&wfds); FD_ZERO(&efds);
        int maxfd = 0;
        for (int i = 0; i < n; ++i) {
            if (snap[i].ev.events & ORBIS_NET_EPOLLIN) FD_SET(hsocks[i], &rfds);
            if (snap[i].ev.events & ORBIS_NET_EPOLLOUT) FD_SET(hsocks[i], &wfds);
            FD_SET(hsocks[i], &efds);
#ifndef _WIN32
            if (hsocks[i] > maxfd) maxfd = hsocks[i];
#endif
        }
        struct timeval tv;
        tv.tv_sec = (long)(slice_us / 1000000);
        tv.tv_usec = (long)(slice_us % 1000000);
        int ready = select(maxfd + 1, &rfds, &wfds, &efds, &tv);
        if (ready > 0) {
            int out_n = 0;
            for (int i = 0; i < n && out_n < maxevents; ++i) {
                uint32_t rev = 0;
                if (FD_ISSET(hsocks[i], &rfds)) rev |= ORBIS_NET_EPOLLIN;
                if (FD_ISSET(hsocks[i], &wfds)) rev |= ORBIS_NET_EPOLLOUT;
                if (FD_ISSET(hsocks[i], &efds)) rev |= ORBIS_NET_EPOLLERR;
                if (rev) {
                    events[out_n] = snap[i].ev;
                    events[out_n].events = rev;
                    ++out_n;
                }
            }
            if (out_n > 0) return out_n;
        }
        if (remaining_us >= 0) {
            remaining_us -= slice_us;
            if (remaining_us <= 0) return 0;
        }
    }
}

typedef struct {
    int64_t tv_sec;
    int64_t tv_usec;
} OrbisTimeval;

static ABI int32_t vo_posix_select(int nfds, uint64_t *rfds, uint64_t *wfds, uint64_t *efds, const OrbisTimeval *timeout) {
    if (nfds < 0) nfds = 0;
    if (nfds > MAX_SOCKETS) nfds = MAX_SOCKETS;
    fd_set hr, hw, he;
    FD_ZERO(&hr); FD_ZERO(&hw); FD_ZERO(&he);
    HostSocket mapped[MAX_SOCKETS];
    int sids[MAX_SOCKETS];
    int count = 0;
    int maxfd = 0;
    pthread_mutex_lock(&net_lock);
    for (int sid = 1; sid < nfds; ++sid) {
        int in_r = rfds && ((rfds[sid / 64] >> (sid % 64)) & 1u);
        int in_w = wfds && ((wfds[sid / 64] >> (sid % 64)) & 1u);
        int in_e = efds && ((efds[sid / 64] >> (sid % 64)) & 1u);
        if (!in_r && !in_w && !in_e) continue;
        if (!sockets[sid].in_use) continue;
        HostSocket hs = sockets[sid].sock;
        mapped[count] = hs;
        sids[count] = sid;
        ++count;
        if (in_r) FD_SET(hs, &hr);
        if (in_w) FD_SET(hs, &hw);
        if (in_e) FD_SET(hs, &he);
#ifndef _WIN32
        if (hs > maxfd) maxfd = hs;
#endif
    }
    pthread_mutex_unlock(&net_lock);

    if (rfds) memset(rfds, 0, ((size_t)(nfds + 63) / 64) * 8);
    if (wfds) memset(wfds, 0, ((size_t)(nfds + 63) / 64) * 8);
    if (efds) memset(efds, 0, ((size_t)(nfds + 63) / 64) * 8);

    if (count == 0) {
        if (timeout && (timeout->tv_sec > 0 || timeout->tv_usec > 0)) {
            uint64_t us = (uint64_t)timeout->tv_sec * 1000000ULL + (uint64_t)timeout->tv_usec;
            if (us > 50000) us = 50000;
#ifdef _WIN32
            compat_sleep_ns(us * 1000ULL);
#else
            usleep((useconds_t)us);
#endif
        }
        return 0;
    }

    struct timeval tv, *tvp = NULL;
    if (timeout) {
        tv.tv_sec = (long)timeout->tv_sec;
        tv.tv_usec = (long)timeout->tv_usec;
        tvp = &tv;
    }
    int r = select(maxfd + 1, rfds ? &hr : NULL, wfds ? &hw : NULL, efds ? &he : NULL, tvp);
    if (r <= 0) return r < 0 ? -1 : 0;

    int total = 0;
    for (int i = 0; i < count; ++i) {
        int sid = sids[i];
        HostSocket hs = mapped[i];
        if (rfds && FD_ISSET(hs, &hr)) { rfds[sid / 64] |= UINT64_C(1) << (sid % 64); ++total; }
        if (wfds && FD_ISSET(hs, &hw)) { wfds[sid / 64] |= UINT64_C(1) << (sid % 64); ++total; }
        if (efds && FD_ISSET(hs, &he)) { efds[sid / 64] |= UINT64_C(1) << (sid % 64); ++total; }
    }
    return total;
}

static ABI int32_t vo_net_resolver_ntoa(int rid, const char *hostname, uint32_t *addr,
                                        int timeout, int retry, int flags) {
    (void)rid; (void)timeout; (void)retry; (void)flags;
    if (!addr) return net_fail(ORBIS_NET_EINVAL);
    printf("VOnline: sceNetResolverStartNtoa('%s') -> 127.0.0.1\n", hostname ? hostname : "");
    *addr = htonl(INADDR_LOOPBACK);
    return 0;
}

static ABI int32_t vo_net_resolver_aton(int rid, const uint32_t *addr, char *hostname,
                                        int len, int timeout, int retry, int flags) {
    (void)rid; (void)addr; (void)timeout; (void)retry; (void)flags;
    if (!hostname || len < 10) return net_fail(ORBIS_NET_EINVAL);
    strcpy(hostname, "localhost");
    return 0;
}

/* ---- libSceNetCtl (connected) ---- */
static ABI int32_t vo_netctl_state(int32_t *state) {
    if (!state) return (int32_t)0x80412107;
    *state = 3; /* SCE_NET_CTL_STATE_IPOBTAINED */
    return 0;
}

static ABI int32_t vo_netctl_info(int code, void *info) {
    if (!info) return (int32_t)0x80412107;
    unsigned char *b = (unsigned char *)info;
    memset(b, 0, 64);
    uint32_t u32 = 0;
    switch (code) {
    case 1: /* DEVICE: 0 = wired */ u32 = 0; memcpy(b, &u32, 4); break;
    case 2: /* ETHER_ADDR */ b[0] = 0x02; b[5] = 0x01; break;
    case 3: /* MTU */ u32 = 1500; memcpy(b, &u32, 4); break;
    case 4: /* LINK: 1 = connected */ u32 = 1; memcpy(b, &u32, 4); break;
    case 14: /* IP_ADDRESS */ strcpy((char *)b, "127.0.0.1"); break;
    case 15: /* NETMASK */ strcpy((char *)b, "255.255.255.0"); break;
    case 16: /* DEFAULT_ROUTE */ strcpy((char *)b, "127.0.0.1"); break;
    case 17: /* PRIMARY_DNS */ strcpy((char *)b, "127.0.0.1"); break;
    case 18: /* SECONDARY_DNS */ strcpy((char *)b, "127.0.0.1"); break;
    default: break;
    }
    return 0;
}

static ABI int32_t vo_netctl_nat(uint32_t *info) {
    if (!info) return (int32_t)0x80412107;
    info[1] = 1; /* STUN_STATUS_OK */
    info[2] = 2; /* NAT_TYPE_2 */
    info[3] = htonl(INADDR_LOOPBACK);
    return 0;
}

/* ---- libSceNpManager & libSceNpAuth (signed in) ---- */
static const char *vo_online_id_str(void) {
    const char *v = getenv("DCP_USER_NAME");
    return (v && *v) ? v : "ScholarPlayer";
}

static ABI int32_t vo_np_state(int32_t user, int32_t *state) {
    (void)user;
    if (!state) return (int32_t)0x80550003;
    *state = 2; /* SCE_NP_STATE_SIGNED_IN */
    return 0;
}

static ABI int32_t vo_np_online_id(int32_t user, void *out) {
    (void)user;
    if (!out) return (int32_t)0x80550003;
    memset(out, 0, 20);
    snprintf((char *)out, 16, "%s", vo_online_id_str());
    static int logged = 0;
    if (!logged++) printf("VOnline: sceNpGetOnlineId -> '%s'\n", (char *)out);
    return 0;
}

static ABI int32_t vo_np_id(int32_t user, void *out) {
    (void)user;
    if (!out) return (int32_t)0x80550003;
    memset(out, 0, 36);
    snprintf((char *)out, 16, "%s", vo_online_id_str());
    static int logged = 0;
    if (!logged++) printf("VOnline: sceNpGetNpId -> '%s'\n", (char *)out);
    return 0;
}

static ABI int32_t vo_np_account_id(int32_t user, uint64_t *out) {
    (void)user;
    if (!out) return (int32_t)0x80550003;
    *out = UINT64_C(0x1122334455667788);
    static int logged = 0;
    if (!logged++) puts("VOnline: sceNpGetAccountIdA -> 0x1122334455667788");
    return 0;
}

static ABI int32_t vo_np_poll_ok(int32_t req, int32_t *result) {
    if (result) *result = 0;
    static int count = 0;
    if (count++ < 10) printf("VOnline: sceNpPollAsync(req=%d, caller=%p) -> finished(0)\n", req, __builtin_return_address(0));
    return 0;
}

static ABI int32_t vo_np_check_avail(int32_t req, const void *id, const void *opt) {
    (void)req; (void)id; (void)opt;
    puts("VOnline: sceNpCheckNpAvailability -> 0");
    return 0;
}

static ABI int32_t vo_np_check_plus(int32_t req, const void *param, uint8_t *result) {
    (void)req; (void)param;
    if (result) *result = 1; /* authorized = true */
    puts("VOnline: sceNpCheckPlus -> authorized=1");
    return 0;
}

static ABI int32_t vo_np_parental(int32_t req, const void *id, int8_t *age, void *info) {
    (void)req; (void)id;
    if (age) *age = 25;
    if (info) memset(info, 0, 4);
    static int logged = 0;
    if (!logged++) puts("VOnline: sceNpGetParentalControlInfo -> age=25, unrestricted");
    return 0;
}

static ABI int32_t vo_np_presence(int32_t user, int32_t *status) {
    (void)user;
    if (status) *status = 1; /* ONLINE */
    static int logged = 0;
    if (!logged++) puts("VOnline: sceNpGetGamePresenceStatus -> 1");
    return 0;
}

static ABI int32_t vo_np_auth_code(int32_t req, const void *param, void *auth_code, int32_t *issuer_id) {
    (void)req; (void)param;
    if (auth_code) {
        memset(auth_code, 0, 136);
        strcpy((char *)auth_code, "SCHOLAR_VONLINE_AUTH_CODE_000001");
    }
    if (issuer_id) *issuer_id = 8;
    puts("VOnline: sceNpAuthGetAuthorizationCode -> dummy code");
    return 0;
}

typedef void (ABI *NpMatching2CtxCb)(uint16_t ctx_id, uint16_t event, uint16_t cause, int32_t err, void *arg);
typedef void (ABI *NpMatching2ReqCb)(uint16_t ctx_id, uint32_t req_id, uint16_t event, int32_t err, const void *data, void *arg);
static NpMatching2CtxCb m2_ctx_cb = NULL;
static void *m2_ctx_arg = NULL;
static uint16_t m2_ctx_id = 0;
static int m2_ctx_pending = 0;

static NpMatching2ReqCb m2_req_cb = NULL;
static void *m2_req_arg = NULL;
static uint32_t m2_next_req_id = 1;
static uint32_t m2_world_req_id = 0;
static int m2_world_pending = 0;

typedef struct {
    uint32_t world_id;
    uint32_t num_of_lobby;
    uint32_t max_lobby_members;
    uint32_t cur_lobby_members;
    uint32_t cur_rooms;
    uint32_t cur_room_members;
    uint8_t pad[40];
} OrbisNpMatching2World;

typedef struct {
    OrbisNpMatching2World *world;
    uint64_t world_num;
} OrbisNpMatching2GetWorldInfoListResponse;

static OrbisNpMatching2World vo_m2_world = {
    .world_id = 1,
    .num_of_lobby = 1,
    .max_lobby_members = 100,
    .cur_lobby_members = 1,
    .cur_rooms = 1,
    .cur_room_members = 1,
};
static OrbisNpMatching2GetWorldInfoListResponse vo_m2_world_resp = {
    .world = &vo_m2_world,
    .world_num = 1,
};

static ABI int32_t vo_np_check_cb(void) {
    static int logged = 0;
    if (!logged++) puts("VOnline: sceNpCheckCallback called");
    if (m2_ctx_pending > 0 && --m2_ctx_pending == 0 && m2_ctx_cb) {
        printf("VOnline: firing Matching2 CONTEXT_EVENT_STARTED (ctx=%u, event=0x6f02)\n", (unsigned)m2_ctx_id);
#ifdef DCP_AOT_BACKEND
        ds2_aot_call6((uintptr_t)m2_ctx_cb, m2_ctx_id, 0x6f02, 0, 0, (uintptr_t)m2_ctx_arg, 0);
#else
        m2_ctx_cb(m2_ctx_id, 0x6f02, 0, 0, m2_ctx_arg);
#endif
    }
    if (m2_world_pending > 0 && --m2_world_pending == 0 && m2_req_cb) {
        printf("VOnline: firing Matching2 GetWorldInfoList response (ctx=%u, req=%u, event=0x0002)\n",
               (unsigned)m2_ctx_id, (unsigned)m2_world_req_id);
#ifdef DCP_AOT_BACKEND
        ds2_aot_call6((uintptr_t)m2_req_cb, m2_ctx_id, m2_world_req_id, 0x0002, 0,
                      (uintptr_t)&vo_m2_world_resp, (uintptr_t)m2_req_arg);
#else
        m2_req_cb(m2_ctx_id, m2_world_req_id, 0x0002, 0, &vo_m2_world_resp, m2_req_arg);
#endif
    }
    return 0;
}

static ABI int32_t vo_np_matching2_set_default_opt(uint16_t ctx_id, const void *opt_param) {
    (void)ctx_id;
    if (opt_param) {
        const uintptr_t *p = (const uintptr_t *)opt_param;
        m2_req_cb = (NpMatching2ReqCb)p[0];
        m2_req_arg = (void *)p[1];
        printf("VOnline: sceNpMatching2SetDefaultRequestOptParam(cb=%p, arg=%p)\n", (void *)m2_req_cb, m2_req_arg);
    }
    return 0;
}

static ABI int32_t vo_np_matching2_get_world_list(uint16_t ctx_id, const void *req_param,
                                                  const void *opt_param, uint32_t *assigned_req_id) {
    (void)ctx_id; (void)req_param;
    if (opt_param) {
        const uintptr_t *p = (const uintptr_t *)opt_param;
        if (p[0]) {
            m2_req_cb = (NpMatching2ReqCb)p[0];
            m2_req_arg = (void *)p[1];
        }
    }
    uint32_t rid = m2_next_req_id++;
    if (assigned_req_id) *assigned_req_id = rid;
    m2_world_req_id = rid;
    m2_world_pending = 3;
    printf("VOnline: sceNpMatching2GetWorldInfoList(ctx=%u) -> req=%u\n", (unsigned)ctx_id, (unsigned)rid);
    return 0;
}

static ABI int32_t vo_np_matching2_reg_ctx_cb(NpMatching2CtxCb cb, void *arg) {
    m2_ctx_cb = cb;
    m2_ctx_arg = arg;
    printf("VOnline: sceNpMatching2RegisterContextCallback(cb=%p, arg=%p)\n", (void *)cb, arg);
    return 0;
}

static ABI int32_t vo_np_matching2_create_ctx(const void *param, uint16_t *ctx_id) {
    (void)param;
    if (ctx_id) *ctx_id = 1;
    puts("VOnline: sceNpMatching2CreateContext -> ctx=1");
    return 0;
}
static ABI int32_t vo_np_matching2_start(uint16_t ctx_id, uint64_t timeout) {
    (void)timeout;
    m2_ctx_id = ctx_id;
    m2_ctx_pending = 5;
    printf("VOnline: sceNpMatching2ContextStart(ctx=%u) -> 0 (callback queued)\n", (unsigned)ctx_id);
    return 0;
}
static ABI int32_t vo_np_matching2_get_server_id(uint16_t ctx_id, uint16_t *server_id) {
    (void)ctx_id;
    if (server_id) *server_id = 1;
    puts("VOnline: sceNpMatching2GetServerId -> 1");
    return 0;
}
static ABI int32_t vo_np_signaling_create_ctx(const void *npid, void *cb, void *arg, uint32_t *ctx_id) {
    (void)npid; (void)cb; (void)arg;
    if (ctx_id) *ctx_id = 1;
    puts("VOnline: sceNpSignalingCreateContext -> ctx=1");
    return 0;
}
static ABI int32_t vo_np_tss_create_ctx(int32_t service_label, const void *np_id) {
    (void)service_label; (void)np_id;
    puts("VOnline: sceNpTssCreateNpTitleCtx -> ctx=1");
    return 1;
}
static ABI int32_t vo_np_tss_get_data_async(int32_t req_id, uint32_t slot_id, void *status, size_t status_size,
                                            void *data, size_t data_size, const void *opt) {
    (void)req_id; (void)data; (void)data_size; (void)opt;
    if (status && status_size >= 24) memset(status, 0, status_size);
    printf("VOnline: sceNpTssGetDataAsync(req=%d, slot=%u) -> 0 (empty)\n", req_id, (unsigned)slot_id);
    return 0;
}
static ABI int32_t vo_np_tus_poll_async(int32_t req_id, int32_t *result) {
    (void)req_id;
    if (result) *result = 0;
    puts("VOnline: sceNpTusPollAsync -> finished(0)");
    return 0;
}
static ABI int32_t vo_np_webapi_create_ctx(int32_t lib_ctx, int32_t user_id) {
    (void)lib_ctx; (void)user_id;
    puts("VOnline: sceNpWebApiCreateContext -> 1");
    return 1;
}
static ABI int32_t vo_np_webapi_ok_id(void) { return 1; }
static ABI int32_t vo_np_webapi_ok(void) { return 0; }
static const char webapi_blocklist_json[] = "{\"start\":0,\"size\":0,\"totalResults\":0,\"blockList\":[],\"friendList\":[]}";
static size_t webapi_read_pos = 0;
static ABI int32_t vo_np_webapi_create_req(int32_t user_ctx, const char *api_group, const char *path,
                                           int32_t method, const void *content, int64_t *req_id) {
    (void)user_ctx; (void)method; (void)content;
    printf("VOnline: sceNpWebApiCreateRequest(group='%s', path='%s')\n",
           api_group ? api_group : "", path ? path : "");
    if (req_id) *req_id = 1;
    pthread_mutex_lock(&net_lock);
    webapi_read_pos = 0;
    pthread_mutex_unlock(&net_lock);
    return 0;
}
static ABI int32_t vo_np_webapi_send_req(int64_t req_id, const void *data, size_t data_size) {
    (void)req_id; (void)data; (void)data_size;
    printf("VOnline: sceNpWebApiSendRequest(req=%lld, size=%zu)\n", (long long)req_id, data_size);
    pthread_mutex_lock(&net_lock);
    webapi_read_pos = 0;
    pthread_mutex_unlock(&net_lock);
    return 0;
}
static ABI int32_t vo_np_webapi_status(int64_t req_id, int32_t *status) {
    (void)req_id;
    puts("VOnline: sceNpWebApiGetHttpStatusCode -> 200");
    if (status) *status = 200;
    return 0;
}
static ABI int32_t vo_np_webapi_read(int64_t req_id, void *buf, size_t size) {
    (void)req_id;
    size_t total = sizeof(webapi_blocklist_json) - 1;
    if (!buf || size == 0) return 0;
    pthread_mutex_lock(&net_lock);
    if (webapi_read_pos >= total) {
        pthread_mutex_unlock(&net_lock);
        return 0;
    }
    size_t n = total - webapi_read_pos;
    if (n > size) n = size;
    memcpy(buf, webapi_blocklist_json + webapi_read_pos, n);
    webapi_read_pos += n;
    pthread_mutex_unlock(&net_lock);
    printf("VOnline: sceNpWebApiReadData -> %zu bytes\n", n);
    return (int32_t)n;
}
static ABI int32_t vo_np_webapi_hdr_len(int64_t req_id, const char *name, size_t *len) {
    (void)req_id;
    printf("VOnline: sceNpWebApiGetHttpResponseHeaderValueLength('%s')\n", name ? name : "");
    if (name && strcmp(name, "Content-Length") == 0) {
        char num[16];
        snprintf(num, sizeof(num), "%zu", sizeof(webapi_blocklist_json) - 1);
        if (len) *len = strlen(num);
        return 0;
    }
    if (len) *len = 0;
    return (int32_t)0x80552915; /* NOT_FOUND */
}
static ABI int32_t vo_np_webapi_hdr_val(int64_t req_id, const char *name, char *val, size_t size) {
    (void)req_id;
    if (name && strcmp(name, "Content-Length") == 0 && val && size > 0) {
        snprintf(val, size, "%zu", sizeof(webapi_blocklist_json) - 1);
        return 0;
    }
    return (int32_t)0x80552915; /* NOT_FOUND */
}

static const RuntimeExport vonline_exports[] = {
    /* libSceNet */
    {"sceNetInit", vo_net_init}, {"sceNetTerm", vo_net_term}, {"sceNetErrnoLoc", vo_net_errno_loc},
    {"sceNetSocket", vo_net_socket}, {"sceNetSocketClose", vo_net_socket_close},
    {"sceNetSocketAbort", vo_net_socket_abort},
    {"sceNetConnect", vo_net_connect}, {"sceNetBind", vo_net_bind},
    {"sceNetListen", vo_net_listen}, {"sceNetAccept", vo_net_accept},
    {"sceNetSend", vo_net_send}, {"sceNetSendto", vo_net_sendto},
    {"sceNetRecv", vo_net_recv}, {"sceNetRecvfrom", vo_net_recvfrom},
    {"sceNetShutdown", vo_net_shutdown}, {"sceNetGetsockname", vo_net_getsockname},
    {"sceNetSetsockopt", vo_net_setsockopt}, {"sceNetGetsockopt", vo_net_getsockopt},
    {"sceNetEpollCreate", vo_net_epoll_create}, {"sceNetEpollDestroy", vo_net_epoll_destroy},
    {"sceNetEpollControl", vo_net_epoll_control}, {"sceNetEpollWait", vo_net_epoll_wait},
    {"sceNetEpollAbort", vo_net_epoll_abort},
    {"select", vo_posix_select},
    {"sceNetResolverStartNtoa", vo_net_resolver_ntoa}, {"sceNetResolverStartAton", vo_net_resolver_aton},
    /* libSceNetCtl */
    {"sceNetCtlGetState", vo_netctl_state}, {"sceNetCtlGetInfo", vo_netctl_info},
    {"sceNetCtlGetNatInfo", vo_netctl_nat},
    /* libSceNpManager / libSceNpAuth */
    {"sceNpGetState", vo_np_state}, {"sceNpGetOnlineId", vo_np_online_id},
    {"sceNpGetNpId", vo_np_id}, {"sceNpGetAccountIdA", vo_np_account_id},
    {"sceNpPollAsync", vo_np_poll_ok},
    {"sceNpCheckNpAvailability", vo_np_check_avail}, {"sceNpCheckNpAvailabilityA", vo_np_check_avail},
    {"sceNpCheckPlus", vo_np_check_plus},
    {"sceNpGetParentalControlInfo", vo_np_parental}, {"sceNpGetParentalControlInfoA", vo_np_parental},
    {"sceNpGetGamePresenceStatus", vo_np_presence},
    {"sceNpAuthPollAsync", vo_np_poll_ok},
    {"sceNpAuthGetAuthorizationCode", vo_np_auth_code}, {"sceNpAuthGetAuthorizationCodeA", vo_np_auth_code},
    {"sceNpCheckCallback", vo_np_check_cb},
    {"sceNpMatching2CreateContext", vo_np_matching2_create_ctx},
    {"sceNpMatching2RegisterContextCallback", vo_np_matching2_reg_ctx_cb},
    {"sceNpMatching2ContextStart", vo_np_matching2_start},
    {"sceNpMatching2GetServerId", vo_np_matching2_get_server_id},
    {"sceNpMatching2SetDefaultRequestOptParam", vo_np_matching2_set_default_opt},
    {"sceNpMatching2GetWorldInfoList", vo_np_matching2_get_world_list},
    {"sceNpSignalingCreateContext", vo_np_signaling_create_ctx},
    {"sceNpTssCreateNpTitleCtx", vo_np_tss_create_ctx},
    {"sceNpTssGetDataAsync", vo_np_tss_get_data_async},
    {"sceNpTusPollAsync", vo_np_tus_poll_async},
    {"sceNpWebApiCreateContext", vo_np_webapi_create_ctx},
    {"sceNpWebApiCreateRequest", vo_np_webapi_create_req},
    {"sceNpWebApiSendRequest", vo_np_webapi_send_req},
    {"sceNpWebApiGetHttpStatusCode", vo_np_webapi_status},
    {"sceNpWebApiReadData", vo_np_webapi_read},
    {"sceNpWebApiGetHttpResponseHeaderValueLength", vo_np_webapi_hdr_len},
    {"sceNpWebApiGetHttpResponseHeaderValue", vo_np_webapi_hdr_val},
    {"sceNpWebApiCreatePushEventFilter", vo_np_webapi_ok_id},
    {"sceNpWebApiRegisterPushEventCallback", vo_np_webapi_ok_id},
    {"sceNpWebApiDeletePushEventFilter", vo_np_webapi_ok},
    {"sceNpWebApiUnregisterPushEventCallback", vo_np_webapi_ok},
};

uintptr_t runtime_vonline_resolve(const char *name) {
    if (!runtime_vonline_enabled()) return 0;
    if (!strncmp(name, "sRVb2Cf0GHg", 11)) return (uintptr_t)vo_np_tss_create_ctx;
    return RUNTIME_LOOKUP(vonline_exports, name);
}
