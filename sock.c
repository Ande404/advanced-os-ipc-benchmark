/*
 * sock.c - TCP-over-loopback and Unix-domain stream socket transports.
 *
 * The listening socket is created before fork(), so the client can connect as soon
 * as it starts without racing the server's bind().
 */
#include "ipcbench.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/un.h>
#include <unistd.h>

/* send() may accept fewer bytes than offered; keep going until all n are queued. */
static void sock_send(struct endpoint *ep, const void *buf, size_t n)
{
    const unsigned char *p = buf;

    while (n > 0) {
        ssize_t r = send(ep->fd, p, n, MSG_NOSIGNAL);

        ep->syscalls++;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            die("send: %s", strerror(errno));
        }
        p += r;
        n -= (size_t)r;
    }
}

/*
 * A stream socket returns whatever has arrived, which for a large message is
 * routinely less than the whole message.  Counting a short read as a full message
 * would desynchronise the ping-pong and quietly shrink the measured latency, so
 * loop until exactly n bytes are in.  This user-space loop is what ordinary
 * applications do; MSG_WAITALL would move the loop into the kernel instead.
 */
static void sock_recv(struct endpoint *ep, void *buf, size_t n)
{
    unsigned char *p = buf;

    while (n > 0) {
        ssize_t r = recv(ep->fd, p, n, 0);

        ep->syscalls++;
        if (r == 0)
            die("recv: peer closed the connection with %zu bytes outstanding", n);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            die("recv: %s", strerror(errno));
        }
        p += r;
        n -= (size_t)r;
    }
}

/*
 * Nagle's algorithm holds back a small segment while earlier data is unacknowledged;
 * in a ping-pong that becomes a wait for the 40 ms delayed ACK.  Set TCP_NODELAY and
 * read it back, so a silent failure cannot leak into the numbers.
 */
static void set_nodelay(int fd)
{
    int one = 1, got = 0;
    socklen_t len = sizeof got;

    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) < 0)
        die("setsockopt(TCP_NODELAY): %s", strerror(errno));
    if (getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &got, &len) < 0 || !got)
        die("TCP_NODELAY is not set after setsockopt()");
}

void sock_setup(struct setup *s)
{
    int one = 1;

    s->listen_fd = socket(s->transport == T_TCP ? AF_INET : AF_UNIX, SOCK_STREAM, 0);
    if (s->listen_fd < 0)
        die("socket: %s", strerror(errno));
    memset(&s->addr, 0, sizeof s->addr);

    if (s->transport == T_TCP) {
        struct sockaddr_in *in = (struct sockaddr_in *)&s->addr;

        /* Allows rebinding a port whose old connections are in TIME_WAIT.  We bind
         * port 0 and let the kernel choose, so this is belt and braces. */
        if (setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0)
            die("setsockopt(SO_REUSEADDR): %s", strerror(errno));
        in->sin_family = AF_INET;
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        in->sin_port = 0;
        s->addrlen = sizeof *in;
    } else {
        struct sockaddr_un *un = (struct sockaddr_un *)&s->addr;
        /* Abstract namespace (leading NUL): no filesystem entry to clean up. */
        int len = snprintf(un->sun_path + 1, sizeof un->sun_path - 1,
                           "ipcbench-%d", (int)getpid());

        un->sun_family = AF_UNIX;
        s->addrlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)len);
    }

    if (bind(s->listen_fd, (struct sockaddr *)&s->addr, s->addrlen) < 0)
        die("bind: %s", strerror(errno));
    /* Learn the port the kernel picked. */
    if (getsockname(s->listen_fd, (struct sockaddr *)&s->addr, &s->addrlen) < 0)
        die("getsockname: %s", strerror(errno));
    if (listen(s->listen_fd, 1) < 0)
        die("listen: %s", strerror(errno));
}

void sock_connect(struct setup *s, bool server, struct endpoint *ep)
{
    int fd;

    if (server) {
        fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0)
            die("accept: %s", strerror(errno));
    } else {
        fd = socket(s->addr.ss_family, SOCK_STREAM, 0);
        if (fd < 0)
            die("socket: %s", strerror(errno));
        if (connect(fd, (struct sockaddr *)&s->addr, s->addrlen) < 0)
            die("connect: %s", strerror(errno));
    }
    close(s->listen_fd);

    if (s->transport == T_TCP)
        set_nodelay(fd);
    ep->fd = fd;
    ep->send = sock_send;
    ep->recv = sock_recv;
}
