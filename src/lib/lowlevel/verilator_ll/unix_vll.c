// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#include "unix_vll.h"
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>


static
int _vll_chan_create_int(struct vll_chan* vc, const char* dev, bool server)
{
    int s, err;
    s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0)
        return -errno;

    struct sockaddr_un address;
    address.sun_family = AF_UNIX;
    if (strlen(dev) >= sizeof(address.sun_path)) {
        close(s);
        return -ENAMETOOLONG;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, dev);

    if (server) {
        err = bind(s, (struct sockaddr*)(&address), sizeof(address));
        if (!err)
            err = listen(s, 2);
    } else {
        err = connect(s, (struct sockaddr*)(&address), sizeof(address));
    }
    if (err) {
        err = -errno;
        close(s);
        return err;
    }

    vc->fd = s;
    return 0;
}


int vll_chan_create(struct vll_chan* vc, const char* dev)
{
    return _vll_chan_create_int(vc, dev, true);
}


int vll_chan_connect(struct vll_chan* vc, const char* dev)
{
    return _vll_chan_create_int(vc, dev, false);
}

int vll_chan_send_sync(struct vll_chan* vc, const uint8_t* data, unsigned size)
{
    int res;
    res = send(vc->fd, data, size, MSG_NOSIGNAL); //MSG_DONTWAIT
    return res;
}

// Blocks until max_size bytes have arrived. Returns max_size, 0 when the
// peer has closed the connection, or -errno.
int vll_chan_recv_sync(struct vll_chan* vc, uint8_t* data, unsigned max_size)
{
    unsigned off = 0;

    while (off < max_size) {
        ssize_t res = recv(vc->fd, data + off, max_size - off, 0);
        if (res == 0)
            return 0;
        if (res < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        off += (unsigned)res;
    }
    return (int)max_size;
}

int vll_chan_close(struct vll_chan* vc)
{
    close(vc->fd);
    return 0;
}





static
int _vll_mem_create_int(struct vll_mem* mm, const char* memfile, size_t maxsz, bool crt)
{
    int fd, res;
    void *addr;

    fd = open(memfile, (crt ? O_CREAT : 0) | O_RDWR, 0666);
    if (fd < 0)
        return -errno;

    if (crt) {
        res = ftruncate(fd, maxsz);
        if (res) {
            res = -errno;
            close(fd);
            return res;
        }
    }

    // No access until vll_mem_protect() opens a range: stray accesses fault
    addr = mmap(NULL, maxsz, PROT_NONE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    if (addr == MAP_FAILED) {
        res = -errno;
        close(fd);
        return res;
    }

    mm->fd = fd;
    mm->addr = addr;
    mm->len = maxsz;
    return 0;
}

int vll_mem_create(struct vll_mem* mm, const char* mem, size_t maxsz)
{
    return _vll_mem_create_int(mm, mem, maxsz, true);
}

int vll_mem_open(struct vll_mem* mm, const char* mem, size_t maxsz)
{
    return _vll_mem_create_int(mm, mem, maxsz, false);
}


int vll_mem_protect(struct vll_mem* mm, uint32_t addr, uint32_t sz, int flags)
{
    int res = mprotect((uint8_t*)mm->addr + addr, sz, flags);
    if (res)
        return -errno;
    return 0;
}

int vll_mem_close(struct vll_mem* mm)
{
    munmap(mm->addr, mm->len);
    close(mm->fd);

    return 0;
}

