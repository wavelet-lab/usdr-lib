// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <usdr_port.h>
#include <stdio.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <memory.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <ws2tcpip.h>
#include <afunix.h>
#else
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif

#include "dm_dev.h"
#include "dm_debug.h"

#include <usdr_logging.h>

static
int usdr_dif_process_cmd(struct usdr_debug_ctx* ctx, char *cmd, unsigned len,
                         char* reply, unsigned rlen)
{
    uint64_t oval = 0;
    int res = -EINVAL;
    int j;
    char *pptr[4] = {NULL,};
    char *str1 = NULL, *saveptr1 = NULL, *token = NULL;

    USDR_LOG("DBGS", USDR_LOG_DEBUG, "got cmd: %s\n", cmd);

    for (j = 0, str1 = cmd; j < 4; j++, str1 = NULL) {
        token = strtok_r(str1, ",", &saveptr1);
        if (token == NULL)
            break;

        pptr[j] = token;
    }


    if (j == 0) {
        // Empty line: there is no command to compare, reply with -EINVAL
    } else if (strcasecmp(pptr[0], "SETU64") == 0 && j == 3) {
        res = usdr_dme_set_uint(ctx->dev, pptr[1], strtoul(pptr[2], NULL, 16));
    } else if (strcasecmp(pptr[0], "GETU64") == 0 && j == 2) {
        res = usdr_dme_get_uint(ctx->dev, pptr[1], &oval);
    } else if (strcasecmp(pptr[0], "LS") == 0 && (j == 1 || j == 2)) {
        const char* pattern = j == 1 ? "*" : pptr[1];
        dme_param_t params[1024];
        res = usdr_dme_filter(ctx->dev, pattern, SIZEOF_ARRAY(params), params);

        int off = 0;
        int q = snprintf(reply, rlen, "OK,%d", res);
        off += q;

        for (j = 0; j < res; j++) {
            q = snprintf(reply + off, rlen - off, ",%s", params[j].fullpath);
            if (q < rlen - off)
                off += q;
            else
                break;
        }
        reply[rlen - 1] = 0;
        return off;
    }

//incorrect_format:
    if (res == 0) {
        return snprintf(reply, rlen, "OK,%016" PRIx64 "\n", oval);
    } else {
        return snprintf(reply, rlen, "FAIL,%d\n", res);
    }
}

#if !defined(__EMSCRIPTEN__)
#define USDR_DEBUG_SOCKET "usdr_debug_pipe"

// The service thread can be cancelled only while it waits in one of the three
// calls below. usdr_dif_free() therefore never stops it in the middle of a
// command or of a log call, and ctx->clifd always tells which client is open.
static int usdr_dif_accept(int sock)
{
    int fd;

    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    fd = accept(sock, NULL, NULL);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    return fd;
}

static ssize_t usdr_dif_read(int fd, char* data, size_t len)
{
    ssize_t res;

    pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
    res = read(fd, data, len);
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

    return res;
}

static int usdr_dif_write(int fd, const char* data, size_t len)
{
    while (len > 0) {
        ssize_t res;

        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
        res = write(fd, data, len);
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);

        if (res < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }

        data += res;
        len -= res;
    }

    return 0;
}

// Serve one client until it disconnects or sends something unusable
static void usdr_dif_serve(struct usdr_debug_ctx* ctx, int fd)
{
    char buffer[4096];
    char reply[16*4096];
    size_t fill = 0; // Bytes of buffer that hold received data

    for (;;) {
        ssize_t res = usdr_dif_read(fd, buffer + fill, sizeof(buffer) - fill);
        if (res < 0 && errno == EINTR)
            continue;
        if (res <= 0)
            return;

        fill += res;

        // A read may bring several commands, or only a part of one: run every
        // complete line and look no further than the data received
        char* line = buffer;
        char* end;
        while ((end = (char*)memchr(line, '\n', buffer + fill - line)) != NULL) {
            // Terminate string
            *end = 0;

            int replen = usdr_dif_process_cmd(ctx, line, end - line,
                                              reply, sizeof(reply));
            if (replen > 0) {
                int wres = usdr_dif_write(fd, reply, replen);
                if (wres) {
                    USDR_LOG("DBGS", USDR_LOG_ERROR, "write() error:%d!\n", wres);
                    return;
                }
            }

            line = end + 1;
        }

        // Keep the unfinished command for the next read
        fill = buffer + fill - line;
        if (fill == sizeof(buffer)) {
            USDR_LOG("DBGS", USDR_LOG_INFO, "Incorrect CMD!\n");
            return;
        }
        memmove(buffer, line, fill);
    }
}

static void* usdr_dif_thread(void* param)
{
    struct usdr_debug_ctx* ctx = (struct usdr_debug_ctx*)param;

    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, NULL);
    pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, NULL);

#ifndef _WIN32
    sigset_t set;

    usdr_set_thread_name("debug_io");
    sigfillset(&set);
    pthread_sigmask(SIG_SETMASK, &set, NULL);
#endif
    USDR_LOG("DBGS", USDR_LOG_INFO, "Starting USDR debug thread\n");

    for (;;) {
        int data_socket = usdr_dif_accept(ctx->fd);
        if (data_socket == -1) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;

            // The listening socket stays open: usdr_dif_free() closes it
            USDR_LOG("DBGS", USDR_LOG_INFO, "Unable to accept socket: error %d\n", errno);
            return NULL;
        }
        ctx->clifd = data_socket;
        USDR_LOG("DBGS", USDR_LOG_INFO, "Connection established\n");

        usdr_dif_serve(ctx, data_socket);

        ctx->clifd = -1;
        close(data_socket);
        USDR_LOG("DBGS", USDR_LOG_INFO, "Connection closed\n");
    }
    return NULL;
}
#endif


int usdr_dif_init(const char *params,
                  pdm_dev_t dev,
                  //void *obj,
                  struct usdr_debug_ctx** octx)
{
#if !defined(__EMSCRIPTEN__)
    int res;
    struct sockaddr_un name;
    struct usdr_debug_ctx* ctx = (struct usdr_debug_ctx*)malloc(sizeof(struct usdr_debug_ctx));
    if (!ctx)
        return -ENOMEM;

    //ctx->obj = obj;
    ctx->dev = dev;
    ctx->clifd = -1;

    // The socket is set up here and not in the thread, so that a failure is
    // reported and usdr_dif_free() always finds valid descriptors in ctx
    ctx->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (ctx->fd == -1) {
        res = -errno;
        USDR_LOG("DBGS", USDR_LOG_ERROR, "Unable to create socket: error %d\n", res);
        goto failed_socket;
    }

    memset(&name, 0, sizeof(struct sockaddr_un));
    name.sun_family = AF_UNIX;
    strncpy(name.sun_path, USDR_DEBUG_SOCKET, sizeof(name.sun_path) - 1);

    unlink(USDR_DEBUG_SOCKET);
    if (bind(ctx->fd, (const struct sockaddr *) &name, sizeof(struct sockaddr_un)) == -1) {
        res = -errno;
        USDR_LOG("DBGS", USDR_LOG_ERROR, "Unable to bind socket `%s`: error %d\n",
                 USDR_DEBUG_SOCKET, res);
        goto failed_setup;
    }

    if (listen(ctx->fd, 20) == -1) {
        res = -errno;
        USDR_LOG("DBGS", USDR_LOG_ERROR, "Unable to listen to socket: error %d\n", res);
        goto failed_setup;
    }

    res = pthread_create(&ctx->debug_thread, NULL, usdr_dif_thread, ctx);
    if (res) {
        res = -res;
        goto failed_setup;
    }

    *octx = ctx;
    return 0;

failed_setup:
    close(ctx->fd);
failed_socket:
    free(ctx);
    return res;
#else
    return 0;
#endif
}


int usdr_dif_free(struct usdr_debug_ctx* ctx)
{
#if !defined(__EMSCRIPTEN__)
    pthread_cancel(ctx->debug_thread);
    pthread_join(ctx->debug_thread, NULL);

    // The thread is gone, nobody else uses the descriptors now
    if (ctx->clifd != -1)
        close(ctx->clifd);
    close(ctx->fd);
    free(ctx);
#endif
    return 0;
}
