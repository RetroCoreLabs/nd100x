/*
 * modem.c - TCP networking for the HDLC modem on a background worker thread.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (c) 2025 Ronny Hansen
 *
 * TCP networking for HDLC modem.
 *
 * Architecture:
 *   - All socket operations run in a background worker thread.
 *   - The emulation thread (Modem_Tick / Modem_SendBytes) never touches a socket.
 *   - Communication is via two lock-protected byte queues (RX and TX).
 *   - Worker handles DNS, connect, accept, reconnect with backoff, recv, send.
 *   - Serial mode: the worker opens a host serial port instead (serial_port.c
 *     holds the platform code) and moves the same bytes through the same
 *     queues. A lost port is reopened every 2 seconds.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "modem.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <time.h>

#include "../devices_types.h"
#include "serial_port.h"

#if defined(__EMSCRIPTEN__)
/* nd100wasm.c - ring buffer consumed by HDLC_PollTxFrame in the JS worker */
void HDLC_QueueTxFrame(int channel, const uint8_t *data, int length);
#endif

/* net_compat.h includes <winsock2.h> on Windows, which MUST precede
 * <windows.h> - anything that might pull windows.h (cpu_types.h's
 * Sleep() path) has to come after net_compat.h to silence the
 * "#warning Please include winsock2.h before windows.h" diagnostic. */
#ifdef MODEM_HAS_NETWORKING
#include "../../ndlib/net_compat.h" /* sockets, poll, WSAStartup */
#endif
#include "../../cpu/cpu_types.h" /* sleep_ms() - portable Sleep/nanosleep */

#ifdef MODEM_HAS_NETWORKING
#ifdef _WIN32
/* gethostbyname + ioctlsocket come from winsock2.h pulled in by
      * net_compat.h; no <netdb.h> on Windows. */
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <netdb.h> /* gethostbyname on POSIX */
#endif

/* Portable non-blocking-mode toggle for a socket. */
static void nd_set_nonblocking(nd_socket_t fd, bool nonblocking)
{
#ifdef _WIN32
    u_long mode = nonblocking ? 1UL : 0UL;
    ioctlsocket(ND_SOCK_NATIVE(fd), FIONBIO, &mode);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
    {
        return;
    }
    if (nonblocking)
    {
        flags |= O_NONBLOCK;
    }
    else
    {
        flags &= ~O_NONBLOCK;
    }
    fcntl(fd, F_SETFL, flags);
#endif
}

/* Is the last socket error the "connect is still in progress" one?
 * POSIX returns EINPROGRESS; Winsock returns WSAEWOULDBLOCK. */
static bool nd_connect_in_progress(void)
{
#ifdef _WIN32
    return nd_last_socket_error() == WSAEWOULDBLOCK;
#else
    return errno == EINPROGRESS;
#endif
}
#endif

// ============================================================================
// Thread-safe queue operations (POSIX only)
// ============================================================================

#ifdef MODEM_HAS_NETWORKING

static void queue_init(ModemQueue *q)
{
    atomic_init(&q->head, 0);
    atomic_init(&q->tail, 0);
    pthread_mutex_init(&q->mtx, NULL);
}

static void queue_destroy(ModemQueue *q)
{
    pthread_mutex_destroy(&q->mtx);
}

// Returns number of bytes actually enqueued (may be less if full)
static int queue_write(ModemQueue *q, const uint8_t *data, int len)
{
    if (len <= 0)
    {
        return 0;
    }
    pthread_mutex_lock(&q->mtx);

    int written = 0;
    for (int i = 0; i < len; i++)
    {
        int next = (q->head + 1) % MODEM_QUEUE_SIZE;
        if (next == q->tail)
        {
            break; // full
        }
        q->buf[q->head] = data[i];
        q->head = next;
        written++;
    }

    pthread_mutex_unlock(&q->mtx);
    return written;
}

// Enqueue ALL bytes, retrying with short sleep until queue has space.
// Never drops data. Used for RX path where losing bytes corrupts HDLC frames.
static int queue_write_all(ModemQueue *q, const uint8_t *data, int len, uint64_t *dropped)
{
    if (len <= 0)
    {
        return 0;
    }
    (void)dropped; // tracked for stats but we never actually drop

    int total_written = 0;
    while (total_written < len)
    {
        int n = queue_write(q, data + total_written, len - total_written);
        total_written += n;
        if (total_written < len)
        {
#if defined(_WIN32) || defined(_WIN64)
            Sleep(0); // yield timeslice on Windows
#else
            usleep(50); // 50us yield on POSIX
#endif
        }
    }
    return total_written;
}

// Returns number of bytes read into dst
static int queue_read(ModemQueue *q, uint8_t *dst, int maxlen)
{
    if (maxlen <= 0)
    {
        return 0;
    }
    pthread_mutex_lock(&q->mtx);

    int count = 0;
    while (count < maxlen && q->tail != q->head)
    {
        dst[count++] = q->buf[q->tail];
        q->tail = (q->tail + 1) % MODEM_QUEUE_SIZE;
    }

    pthread_mutex_unlock(&q->mtx);
    return count;
}

// Check if queue has data (peek without the lock, for the hot path). head and tail are atomic; an
// answer that is out of date is right at the next look. The bytes are read with the lock held.
static bool queue_has_data(ModemQueue *q)
{
    return atomic_load_explicit(&q->head, memory_order_relaxed) !=
           atomic_load_explicit(&q->tail, memory_order_relaxed);
}

#endif /* MODEM_HAS_NETWORKING */

// ============================================================================
// Socket helpers
// ============================================================================

#ifdef MODEM_HAS_NETWORKING

static void set_nodelay(nd_socket_t fd)
{
    int flag = 1;
    setsockopt(ND_SOCK_NATIVE(fd), IPPROTO_TCP, TCP_NODELAY, (const char *)&flag, sizeof(flag));
}

// ============================================================================
// Worker thread: handles ALL networking
// ============================================================================

// Resolve hostname. Returns 0 on success, -1 on failure.
// This may block for DNS - that's fine, we're in the worker thread.
static int resolve_address(const char *host, int port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);

    // Try numeric IP first (instant)
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1)
    {
        return 0;
    }

    // DNS lookup (may take seconds - worker thread, so that's fine)
    struct hostent *he = gethostbyname(host);
    if (!he)
    {
        return -1;
    }
    memcpy(&out->sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    return 0;
}

// Try to connect. Returns connected fd or ND_INVALID_SOCKET.
// Uses poll with timeout so it never blocks indefinitely.
static nd_socket_t try_connect(struct sockaddr_in *addr, int timeout_ms)
{
    nd_socket_t fd = (nd_socket_t)socket(AF_INET, SOCK_STREAM, 0);
    if (fd == ND_INVALID_SOCKET)
    {
        return ND_INVALID_SOCKET;
    }

    // Set non-blocking for connect so we can give it a timeout.
    nd_set_nonblocking(fd, true);

    int ret = connect(ND_SOCK_NATIVE(fd), (struct sockaddr *)addr, sizeof(*addr));
    if (ret == 0)
    {
        // Connected instantly
        nd_set_nonblocking(fd, false); // restore blocking
        set_nodelay(fd);
        return fd;
    }

    if (!nd_connect_in_progress())
    {
        nd_socket_close(fd);
        return ND_INVALID_SOCKET;
    }

    // Wait for connect with timeout
    nd_pollfd_t pfd;
    pfd.fd = ND_SOCK_NATIVE(fd);
    pfd.events = POLLOUT;
    pfd.revents = 0;
    ret = nd_poll(&pfd, 1, timeout_ms);

    if (ret <= 0)
    {
        // Timeout or error
        nd_socket_close(fd);
        return ND_INVALID_SOCKET;
    }

    if (pfd.revents & (POLLERR | POLLHUP))
    {
        nd_socket_close(fd);
        return ND_INVALID_SOCKET;
    }

    // Check SO_ERROR to confirm the connect actually succeeded.
    int err = 0;
    nd_socklen_t errlen = sizeof(err);
    getsockopt(ND_SOCK_NATIVE(fd), SOL_SOCKET, SO_ERROR, (char *)&err, &errlen);
    if (err != 0)
    {
        nd_socket_close(fd);
        return ND_INVALID_SOCKET;
    }

    nd_set_nonblocking(fd, false); // restore blocking
    set_nodelay(fd);
    return fd;
}

// Sleep helper that checks shutdown flag, returns true if shutdown requested
static bool sleep_check_shutdown(ModemState *modem, int seconds)
{
    for (int i = 0; i < seconds * 10; i++)
    {
        if (atomic_load(&modem->shutdownReq))
        {
            return true;
        }
        sleep_ms(100); // 100ms (portable - Sleep/nanosleep)
    }
    return atomic_load(&modem->shutdownReq);
}

// ---- SERVER WORKER ----
static void *server_worker(void *arg)
{
    ModemState *modem = (ModemState *)arg;

    nd_socket_t listen_fd = (nd_socket_t)socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd == ND_INVALID_SOCKET)
    {
        LOG(LOG_CAT_NET, LOG_ERROR, "Modem: Failed to create listen socket (err %d)\n",
            nd_last_socket_error());
        return NULL;
    }

    int reuse = 1;
    setsockopt(ND_SOCK_NATIVE(listen_fd), SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse,
               sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)modem->port);

    if (bind(ND_SOCK_NATIVE(listen_fd), (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        LOG(LOG_CAT_NET, LOG_ERROR, "Modem: Failed to bind port %d (err %d)\n", modem->port,
            nd_last_socket_error());
        nd_socket_close(listen_fd);
        return NULL;
    }

    if (listen(ND_SOCK_NATIVE(listen_fd), 1) < 0)
    {
        LOG(LOG_CAT_NET, LOG_ERROR, "Modem: Failed to listen (err %d)\n", nd_last_socket_error());
        nd_socket_close(listen_fd);
        return NULL;
    }

    LOG(LOG_CAT_NET, LOG_INFO, "Modem: Listening on port %d\n", modem->port);

    while (!atomic_load(&modem->shutdownReq))
    {
        // Accept with timeout so we can check shutdown
        nd_pollfd_t pfd;
        pfd.fd = ND_SOCK_NATIVE(listen_fd);
        pfd.events = POLLIN;
        pfd.revents = 0;
        int ret = nd_poll(&pfd, 1, 500); // 500ms timeout
        if (ret <= 0)
        {
            continue;
        }

        struct sockaddr_in peer;
        nd_socklen_t peerlen = sizeof(peer);
        nd_socket_t client_fd =
            (nd_socket_t)accept(ND_SOCK_NATIVE(listen_fd), (struct sockaddr *)&peer, &peerlen);
        if (client_fd == ND_INVALID_SOCKET)
        {
            continue;
        }

        set_nodelay(client_fd);
        LOG(LOG_CAT_NET, LOG_INFO, "Modem: Accepted connection from %s:%d\n",
            inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
        atomic_store(&modem->connected, true);

        // Service this connection: shuttle data between socket and queues
        while (!atomic_load(&modem->shutdownReq))
        {
            nd_pollfd_t fds;
            fds.fd = ND_SOCK_NATIVE(client_fd);
            fds.events = POLLIN;
            fds.revents = 0;

            // Check if we have TX data to send
            if (queue_has_data(&modem->txQueue))
            {
                fds.events |= POLLOUT;
            }

            int pr = nd_poll(&fds, 1, 100); // 100ms
            if (pr < 0)
            {
                break;
            }

            // Read from socket -> RX queue
            if (fds.revents & POLLIN)
            {
                uint8_t buf[4096];
                int n = recv(ND_SOCK_NATIVE(client_fd), (char *)buf, (int)sizeof(buf), 0);
                if (n <= 0)
                {
                    break; // disconnect or error
                }
                queue_write_all(&modem->rxQueue, buf, n, &modem->rxDropped);
            }

            // Write TX queue -> socket
            if (fds.revents & POLLOUT)
            {
                uint8_t buf[4096];
                int n = queue_read(&modem->txQueue, buf, sizeof(buf));
                if (n > 0)
                {
                    int sent = 0;
                    while (sent < n)
                    {
                        int w = send(ND_SOCK_NATIVE(client_fd), (const char *)(buf + sent),
                                     n - sent, MSG_NOSIGNAL);
                        if (w <= 0)
                        {
                            break;
                        }
                        sent += w;
                    }
                }
            }

            if (fds.revents & (POLLERR | POLLHUP))
            {
                break;
            }
        }

        // Connection ended
        nd_socket_close(client_fd);
        atomic_store(&modem->connected, false);
        LOG(LOG_CAT_NET, LOG_INFO, "Modem: Client disconnected, waiting for new connection...\n");
    }

    nd_socket_close(listen_fd);
    return NULL;
}

// ---- CLIENT WORKER ----
// Service one connected socket: move bytes between the socket and the
// modem queues until the peer closes, an error occurs or shutdown is asked.
static void service_connection(ModemState *modem, nd_socket_t client_fd)
{
    while (!atomic_load(&modem->shutdownReq))
    {
        nd_pollfd_t fds;
        fds.fd = ND_SOCK_NATIVE(client_fd);
        fds.events = POLLIN;
        fds.revents = 0;

        if (queue_has_data(&modem->txQueue))
        {
            fds.events |= POLLOUT;
        }

        int pr = nd_poll(&fds, 1, 100);
        if (pr < 0)
        {
            break;
        }

        if (fds.revents & POLLIN)
        {
            uint8_t buf[4096];
            int n = recv(ND_SOCK_NATIVE(client_fd), (char *)buf, (int)sizeof(buf), 0);
            if (n <= 0)
            {
                break;
            }
            queue_write_all(&modem->rxQueue, buf, n, &modem->rxDropped);
        }

        if (fds.revents & POLLOUT)
        {
            uint8_t buf[4096];
            int n = queue_read(&modem->txQueue, buf, sizeof(buf));
            if (n > 0)
            {
                int sent = 0;
                while (sent < n)
                {
                    int w = send(ND_SOCK_NATIVE(client_fd), (const char *)(buf + sent), n - sent,
                                 MSG_NOSIGNAL);
                    if (w <= 0)
                    {
                        return;
                    }
                    sent += w;
                }
            }
        }

        if (fds.revents & (POLLERR | POLLHUP))
        {
            break;
        }
    }
}

static void *client_worker(void *arg)
{
    ModemState *modem = (ModemState *)arg;
    const char *host = modem->address[0] ? modem->address : "localhost";
    int attempt = 0;

    // Resolve address (may block for DNS - fine, we're in worker thread)
    struct sockaddr_in addr;
    if (resolve_address(host, modem->port, &addr) < 0)
    {
        LOG(LOG_CAT_NET, LOG_ERROR, "Modem: Failed to resolve '%s' - giving up\n", host);
        return NULL;
    }
    LOG(LOG_CAT_NET, LOG_DEBUG, "Modem: Resolved %s -> %s\n", host, inet_ntoa(addr.sin_addr));

    while (!atomic_load(&modem->shutdownReq))
    {
        attempt++;
        LOG(LOG_CAT_NET, LOG_DEBUG, "Modem: Connecting to %s:%d (attempt %d)...\n", host,
            modem->port, attempt);

        nd_socket_t client_fd = try_connect(&addr, 5000); // 5 second timeout
        if (client_fd == ND_INVALID_SOCKET)
        {
            // Backoff: 1s, 2s, 4s, 8s, 16s, 30s max
            int delay = 1;
            for (int i = 1; i < attempt && i < 5; i++)
            {
                delay *= 2;
            }
            if (delay > 30)
            {
                delay = 30;
            }
            LOG(LOG_CAT_NET, LOG_WARN, "Modem: Connect failed, retry in %d seconds\n", delay);
            if (sleep_check_shutdown(modem, delay))
            {
                break;
            }
            continue;
        }

        LOG(LOG_CAT_NET, LOG_INFO, "Modem: Connected to %s:%d\n", host, modem->port);
        atomic_store(&modem->connected, true);
        attempt = 0; // reset backoff on success

        service_connection(modem, client_fd);

        nd_socket_close(client_fd);
        atomic_store(&modem->connected, false);
        LOG(LOG_CAT_NET, LOG_INFO, "Modem: Disconnected from %s:%d\n", host, modem->port);

        if (!atomic_load(&modem->shutdownReq))
        {
            LOG(LOG_CAT_NET, LOG_DEBUG, "Modem: Will reconnect in 1 second\n");
            if (sleep_check_shutdown(modem, 1))
            {
                break;
            }
        }
    }

    return NULL;
}

// ---- SERIAL WORKER ----
// Seconds between tries to open a serial port that is missing or was lost.
#define SERIAL_REOPEN_DELAY_S 2

// Move bytes between one open serial port and the modem queues until the
// port is lost or shutdown is asked. Same queues the TCP workers use, so
// the HDLC device sees no difference.
static void service_serial(ModemState *modem, SerialPort *port)
{
    while (!atomic_load(&modem->shutdownReq))
    {
        uint8_t buf[4096];

        if (queue_has_data(&modem->txQueue))
        {
            int n = queue_read(&modem->txQueue, buf, sizeof(buf));
            if (n > 0 && serial_port_write(port, buf, n) != 0)
            {
                return;
            }
        }

        // Waits at most SERIAL_PORT_READ_TIMEOUT_MS, so TX is never held long.
        int got = serial_port_read(port, buf, sizeof(buf));
        if (got < 0)
        {
            return;
        }
        if (got > 0)
        {
            queue_write_all(&modem->rxQueue, buf, got, &modem->rxDropped);
        }
    }
}

static void *serial_worker(void *arg)
{
    ModemState *modem = (ModemState *)arg;
    SerialPort port;
    bool warned = false;

    serial_port_init(&port);
    while (!atomic_load(&modem->shutdownReq))
    {
        if (serial_port_open(&port, modem->address, modem->baud) != 0)
        {
            // Say it once, then keep trying quietly: a gateway may be
            // plugged in later.
            if (!warned)
            {
                LOG(LOG_CAT_HDLC, LOG_WARN,
                    "Modem: serial port %s not available, retrying every %d s\n", modem->address,
                    SERIAL_REOPEN_DELAY_S);
                warned = true;
            }
            if (sleep_check_shutdown(modem, SERIAL_REOPEN_DELAY_S))
            {
                break;
            }
            continue;
        }
        warned = false;
        atomic_store(&modem->connected, true);

        service_serial(modem, &port);

        atomic_store(&modem->connected, false);
        serial_port_close(&port);
        if (!atomic_load(&modem->shutdownReq))
        {
            LOG(LOG_CAT_HDLC, LOG_WARN, "Modem: serial port %s lost, will try to reopen\n",
                modem->address);
            if (sleep_check_shutdown(modem, SERIAL_REOPEN_DELAY_S))
            {
                break;
            }
        }
    }
    serial_port_close(&port);
    return NULL;
}

#endif /* MODEM_HAS_NETWORKING */

// ============================================================================
// Public API - called from emulation thread
// ============================================================================

void modem_init(ModemState *modem, Device *hdlc_device)
{
    if (!modem)
    {
        return;
    }
    memset(modem, 0, sizeof(ModemState));
    modem->hdlcDevice = hdlc_device;

#ifdef MODEM_HAS_NETWORKING
    // Refcounted - on Windows this calls WSAStartup; no-op on POSIX.
    // Paired with nd_net_shutdown() in Modem_Destroy.
    nd_net_init();
    queue_init(&modem->rxQueue);
    queue_init(&modem->txQueue);
    atomic_store(&modem->connected, false);
    atomic_store(&modem->networkStarted, false);
    atomic_store(&modem->shutdownReq, false);
#endif
}

void modem_destroy(ModemState *modem)
{
    if (!modem)
    {
        return;
    }

#ifdef MODEM_HAS_NETWORKING
    // Signal worker to stop and wait for it
    atomic_store(&modem->shutdownReq, true);
    if (modem->workerRunning)
    {
        pthread_join(modem->workerThread, NULL);
        modem->workerRunning = false;
    }
    queue_destroy(&modem->rxQueue);
    queue_destroy(&modem->txQueue);
    nd_net_shutdown();
#endif

    atomic_store(&modem->connected, false);
    atomic_store(&modem->networkStarted, false);
}

void modem_start(ModemState *modem, bool is_server, const char *address, int port)
{
    if (!modem)
    {
        return;
    }

    modem->isServer = is_server;
    modem->port = port;
    if (address)
    {
        snprintf(modem->address, sizeof(modem->address), "%s", address);
    }

#ifdef MODEM_HAS_NETWORKING
    atomic_store(&modem->networkStarted, true);

    // Spawn worker thread - ALL socket ops happen there
    int err;
    if (is_server)
    {
        err = pthread_create(&modem->workerThread, NULL, server_worker, modem);
    }
    else
    {
        err = pthread_create(&modem->workerThread, NULL, client_worker, modem);
    }

    if (err != 0)
    {
        LOG(LOG_CAT_NET, LOG_ERROR, "Modem: Failed to create worker thread: %s\n", strerror(err));
    }
    else
    {
        modem->workerRunning = true;
    }
#else
    /* Emscripten: no host TCP; WASM Init calls Modem_StartWasmBridge */
    atomic_store(&modem->networkStarted, true);
    atomic_store(&modem->connected, false);
#endif

#if defined(MODEM_HAS_NETWORKING)
    /* Native: line signals up once modem worker is started */
    modem->dataSetReady = true;
    modem->signalDetector = true;
    if (modem->onDataSetReady)
    {
        modem->onDataSetReady(modem->hdlcDevice, true);
    }
    if (modem->onSignalDetector)
    {
        modem->onSignalDetector(modem->hdlcDevice, true);
    }
#elif defined(__EMSCRIPTEN__)
    /* Browser: defer DSR/SD until gateway TCP client connects (0x12 carrier) */
    modem->dataSetReady = false;
    modem->signalDetector = false;
#endif
}

void modem_start_serial(ModemState *modem, const char *device, int baud)
{
    if (!modem || !device || device[0] == '\0')
    {
        return;
    }

#ifdef MODEM_HAS_NETWORKING
    modem->isServer = false;
    modem->isSerial = true;
    modem->port = 0;
    modem->baud = baud;
    snprintf(modem->address, sizeof(modem->address), "%s", device);

    atomic_store(&modem->networkStarted, true);
    int err = pthread_create(&modem->workerThread, NULL, serial_worker, modem);
    if (err != 0)
    {
        LOG(LOG_CAT_HDLC, LOG_ERROR, "Modem: Failed to create serial worker thread: %s\n",
            strerror(err));
        return;
    }
    modem->workerRunning = true;

    /* Line signals up once the worker is started, as for TCP. */
    modem->dataSetReady = true;
    modem->signalDetector = true;
    if (modem->onDataSetReady)
    {
        modem->onDataSetReady(modem->hdlcDevice, true);
    }
    if (modem->onSignalDetector)
    {
        modem->onSignalDetector(modem->hdlcDevice, true);
    }
#else
    (void)baud;
    LOG(LOG_CAT_HDLC, LOG_ERROR, "Modem: serial port %s: not available in this build\n", device);
#endif
}

// Called from CPU loop. Never touches a socket. Just drains RX queue.
void modem_tick(ModemState *modem)
{
    if (!modem || !atomic_load(&modem->networkStarted))
    {
        return;
    }

#ifdef MODEM_HAS_NETWORKING
    // Drain RX queue into HDLC receiver (no syscalls, just memcpy from queue)
    if (queue_has_data(&modem->rxQueue) && modem->onReceivedData)
    {
        uint8_t buf[4096];
        int n = queue_read(&modem->rxQueue, buf, sizeof(buf));
        if (n > 0)
        {
            modem->bytesRx += n;
            modem->onReceivedData(modem->hdlcDevice, buf, n);
        }
    }
#endif
}

// Called from emulation. Enqueues to TX queue, worker sends it.
void modem_send_byte(ModemState *modem, uint8_t data)
{
    if (!modem)
    {
        return;
    }
    if (!atomic_load(&modem->connected))
    {
        // Not connected - byte dropped (SINTRAN may send before TCP connects)
        return;
    }

#ifdef MODEM_HAS_NETWORKING
    queue_write_all(&modem->txQueue, &data, 1, &modem->txDropped);
    modem->bytesTx++;
#elif defined(__EMSCRIPTEN__)
    HDLC_QueueTxFrame(modem->wasmBridgeChannel, &data, 1);
    modem->bytesTx++;
#endif
}

void modem_send_bytes(ModemState *modem, const uint8_t *data, int length)
{
    if (!modem || !data || length <= 0 || !atomic_load(&modem->connected))
    {
        return;
    }

#ifdef MODEM_HAS_NETWORKING
    queue_write_all(&modem->txQueue, data, length, &modem->txDropped);
    modem->bytesTx += length;
#elif defined(__EMSCRIPTEN__)
    HDLC_QueueTxFrame(modem->wasmBridgeChannel, data, length);
    modem->bytesTx += length;
#endif
}

// ============================================================================
// Modem signal functions - called from emulation thread
// ============================================================================

void modem_set_dtr(ModemState *modem, bool value)
{
    if (!modem || modem->dataTerminalReady == value)
    {
        return;
    }
    modem->dataTerminalReady = value;
    modem_set_dsr(modem, value);
    if (modem->onDataTerminalReady)
    {
        modem->onDataTerminalReady(modem->hdlcDevice, value);
    }
}

void modem_set_rts(ModemState *modem, bool value)
{
    if (!modem || modem->requestToSend == value)
    {
        return;
    }
    modem->requestToSend = value;
    modem_set_cts(modem, value);
    if (modem->onRequestToSend)
    {
        modem->onRequestToSend(modem->hdlcDevice, value);
    }
}

void modem_set_dsr(ModemState *modem, bool value)
{
    if (!modem || modem->dataSetReady == value)
    {
        return;
    }
    modem->dataSetReady = value;
    if (modem->onDataSetReady)
    {
        modem->onDataSetReady(modem->hdlcDevice, value);
    }
}

void modem_set_cts(ModemState *modem, bool value)
{
    if (!modem || modem->clearToSend == value)
    {
        return;
    }
    modem->clearToSend = value;
    if (modem->onClearToSend)
    {
        modem->onClearToSend(modem->hdlcDevice, value);
    }
}

void modem_get_line_inputs(const ModemState *modem, bool *signal_detector, bool *data_set_ready,
                           bool *ring_indicator, bool *clear_to_send)
{
    bool sd = false;
    bool dsr = false;
    bool ri = false;
    bool cts = false;
    if (modem)
    {
        sd = modem->signalDetector;
        dsr = modem->dataSetReady;
        ri = modem->ringIndicator;
        cts = modem->clearToSend;
    }
    if (signal_detector)
    {
        *signal_detector = sd;
    }
    if (data_set_ready)
    {
        *data_set_ready = dsr;
    }
    if (ring_indicator)
    {
        *ring_indicator = ri;
    }
    if (clear_to_send)
    {
        *clear_to_send = cts;
    }
}

// ============================================================================
// Callback setup
// ============================================================================

void modem_set_received_data_callback(ModemState *modem, ModemDataCallback callback)
{
    if (modem)
    {
        modem->onReceivedData = callback;
    }
}
void modem_set_ring_indicator_callback(ModemState *modem, ModemSignalCallback callback)
{
    if (modem)
    {
        modem->onRingIndicator = callback;
    }
}
void modem_set_data_set_ready_callback(ModemState *modem, ModemSignalCallback callback)
{
    if (modem)
    {
        modem->onDataSetReady = callback;
    }
}
void modem_set_signal_detector_callback(ModemState *modem, ModemSignalCallback callback)
{
    if (modem)
    {
        modem->onSignalDetector = callback;
    }
}
void modem_set_clear_to_send_callback(ModemState *modem, ModemSignalCallback callback)
{
    if (modem)
    {
        modem->onClearToSend = callback;
    }
}
void modem_set_request_to_send_callback(ModemState *modem, ModemSignalCallback callback)
{
    if (modem)
    {
        modem->onRequestToSend = callback;
    }
}
void modem_set_data_terminal_ready_callback(ModemState *modem, ModemSignalCallback callback)
{
    if (modem)
    {
        modem->onDataTerminalReady = callback;
    }
}

#if defined(__EMSCRIPTEN__)
void modem_set_wasm_bridge_channel(ModemState *modem, int channel)
{
    if (!modem)
    {
        return;
    }
    modem->wasmBridgeChannel = channel;
}

void modem_start_wasm_bridge(ModemState *modem)
{
    if (!modem)
    {
        return;
    }
    atomic_store(&modem->networkStarted, true);
    atomic_store(&modem->connected, false);
    modem->dataSetReady = false;
    modem->signalDetector = false;
}

void modem_set_carrier_present(ModemState *modem, bool present)
{
    if (!modem)
    {
        return;
    }
    atomic_store(&modem->connected, present);
    modem->dataSetReady = present;
    modem->signalDetector = present;
    if (modem->onDataSetReady)
    {
        modem->onDataSetReady(modem->hdlcDevice, present);
    }
    if (modem->onSignalDetector)
    {
        modem->onSignalDetector(modem->hdlcDevice, present);
    }
}
#endif
