// Copyright (c) 2023-2026 Wavelet Lab
// SPDX-License-Identifier: MIT

// Transport to a gateware simulation (usdr-fpga, tools/verilator).
//
// The simulation daemon runs the application core of a board and models its
// PCIe user interface on the transaction level. This plugin takes the place
// of the PCIe kernel driver (pcie_uram/driver/usdr_pcie_uram.c) and follows
// it step by step, so the device code above sees the same behaviour:
//
//  - registers: MemWr / MemRd of big-endian words in BAR0;
//  - events: every event goes to notification bucket 0, a ring of 16-byte
//    records in host memory, announced by MSI 0;
//  - streams: DMA buffers in host memory, addresses written to the stream
//    configuration registers.
//
// Host memory is the 4 GiB sparse file `<socket>.mmap`, mapped by both sides.
//
// Connection string: bus=verilator or bus=verilator/<socket path>. Without
// a bus the plugin tries ./verilator.sock (or $USDR_VERILATOR_SOCK) after the
// real transports. Other parameters:
//   timescale=<n>   multiply all timeouts by n (default 1000): the simulated
//                   device is several hundred times slower than the real one

#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <endian.h>
#include <errno.h>
#include <pthread.h>
#include <time.h>

#include <usdr_port.h>
#include <usdr_logging.h>

#include "../device/device.h"
#include "../device/device_bus.h"
#include "../device/device_names.h"
#include "../device/device_vfs.h"
#include "../device/device_cores.h"

#include "../ipblks/si2c.h"
#include "../ipblks/rffe.h"
#include "../ipblks/spiext.h"

#include "unix_vll.h"
#include "verilatorll_wrap.h"
#include "vpu.h"

enum {
    MAX_TAGS = 32,
    MAX_INTERRUPTS = 32,
    MAX_READ_DW = 32,
    MAX_STREAMS = DBMAX_SRX + DBMAX_STX,
    STAT_MAX_SZ = 64,

    SIM_PAGE_SIZE = 4096,
    BUCKET_RECORDS = 256,

    DEF_TIMESCALE = 1000,
    TO_LS_MS = 1000,          // SPI / I2C / RFFE completion, as in the kernel driver
    TO_REG_MS = 1000,
};

#define MMAP_SIZE         0x100000000ull

// Layout of the simulated physical memory
#define PHYS_NTFY_BASE    0xfee00000u
#define PHYS_STREAM_BASE  0x10000000u
#define PHYS_STREAM_STEP  0x08000000u   // per stream

struct event_data_log {
    uint32_t stat_data[4 * STAT_MAX_SZ];
    uint64_t stat_wptr;
    uint64_t stat_rptr;
};

struct stream_state {
    unsigned dma_bufs;
    unsigned dma_buf_sz;      // page aligned
    unsigned cfg_bufsize;
    uint32_t phys;            // address of buffer 0

    unsigned bufavail;
    unsigned bno;

    uint64_t oob_cache[96];
    unsigned oob_size;
    unsigned oob_idx;

    void* param;
    soft_tx_commit_fn_t soft_tx_fn;
};

struct verilator_dev
{
    struct lowlevel_dev ll;

    char name[128];
    device_id_t devid;
    device_bus_t db;

    struct vll_chan vch;
    struct vll_mem  vchm;
    bool chan_open;
    bool mem_open;
    unsigned timescale;

    pthread_mutex_t tx_mtx;   // socket writes
    pthread_mutex_t mtx;      // everything below
    pthread_cond_t  cond;
    bool mtx_ready;

    pthread_t iothread;
    bool iothread_started;
    bool terminated;
    int  link_error;

    // Register reads in flight
    uint32_t tags_busy;
    uint32_t tags_done;
    int      tag_status[MAX_TAGS];
    uint32_t rb[MAX_TAGS][MAX_READ_DW];

    // Events
    unsigned irq_ev_cnt[MAX_INTERRUPTS];
    uint32_t rb_ev_data[MAX_INTERRUPTS];
    struct event_data_log streaming[MAX_INTERRUPTS];
    uint32_t bucket_rptr;

    unsigned spi_int_number[DBMAX_SPI_BUSES];
    unsigned i2c_int_number[DBMAX_I2C_BUSES];
    unsigned rffe_int_number[DBMAX_RFFE_BUSES];
    unsigned stream_int_number[MAX_STREAMS];
    unsigned stream_cap[MAX_STREAMS];
    unsigned stream_cnf_base[MAX_STREAMS];
    unsigned stream_cfg_base[MAX_STREAMS];
    unsigned stream_core[MAX_STREAMS];
    unsigned streams_count;

    struct stream_state streams[MAX_STREAMS];

    struct i2c_cache i2cc[4 * DBMAX_I2C_BUSES];
    uint32_t i2clut[DBMAX_I2C_BUSES];
};
typedef struct verilator_dev verilator_dev_t;


static void veri_deadline(struct timespec* ts, uint64_t ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts->tv_nsec >= 1000000000) {
        ts->tv_nsec -= 1000000000;
        ts->tv_sec++;
    }
}

////////////////////////////////////////////////////////////////////////////////
// Register access. Words are big-endian in BAR0 (usdr_writel / usdr_readl).

static int veri_memwr(verilator_dev_t* d, unsigned dwoff, const uint32_t* be_dw, unsigned n)
{
    int res;

    if (d->link_error)
        return d->link_error;

    pthread_mutex_lock(&d->tx_mtx);
    res = vpu_send_memwr32(&d->vch, dwoff * 4, be_dw, n);
    pthread_mutex_unlock(&d->tx_mtx);
    return res;
}

static int veri_reg_wr32(verilator_dev_t* d, unsigned dwoff, uint32_t value)
{
    uint32_t v = htobe32(value);

    USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_TRACE, "Write[%d] <= %08x\n", dwoff, value);
    return veri_memwr(d, dwoff, &v, 1);
}

// One MemWr of two words: `hi` lands in register dwoff, `lo` in dwoff + 1 (usdr_writeq)
static int veri_reg_wr64(verilator_dev_t* d, unsigned dwoff, uint32_t hi, uint32_t lo)
{
    uint32_t v[2] = { htobe32(hi), htobe32(lo) };

    USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_TRACE, "Write64[%d] <= %08x_%08x\n", dwoff, hi, lo);
    return veri_memwr(d, dwoff, v, 2);
}

static int veri_reg_rd32(verilator_dev_t* d, unsigned dwoff, uint32_t* value)
{
    struct timespec ts;
    int res = 0;
    int tag = -1;

    pthread_mutex_lock(&d->mtx);
    while (!d->link_error && d->tags_busy == ~0u)
        pthread_cond_wait(&d->cond, &d->mtx);
    if (!d->link_error) {
        for (tag = 0; tag < MAX_TAGS; tag++) {
            if (!(d->tags_busy & (1u << tag)))
                break;
        }
        d->tags_busy |= (1u << tag);
        d->tags_done &= ~(1u << tag);
    }
    pthread_mutex_unlock(&d->mtx);

    if (tag < 0)
        return d->link_error;

    pthread_mutex_lock(&d->tx_mtx);
    res = vpu_send_memrdreq32(&d->vch, dwoff * 4, 1, tag);
    pthread_mutex_unlock(&d->tx_mtx);

    pthread_mutex_lock(&d->mtx);
    if (res == 0) {
        veri_deadline(&ts, (uint64_t)TO_REG_MS * d->timescale);
        while (!d->link_error && !(d->tags_done & (1u << tag))) {
            if (pthread_cond_timedwait(&d->cond, &d->mtx, &ts) == ETIMEDOUT) {
                res = -ETIMEDOUT;
                break;
            }
        }
        if (res == 0)
            res = (d->tags_done & (1u << tag)) ? d->tag_status[tag] : d->link_error;
        if (res == 0)
            *value = be32toh(d->rb[tag][0]);
    }
    d->tags_busy &= ~(1u << tag);
    pthread_cond_broadcast(&d->cond);
    pthread_mutex_unlock(&d->mtx);

    if (res) {
        USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_ERROR, "Read [%d] failed: %d\n", dwoff, res);
    } else {
        USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_TRACE, "Read [%d] => %08x\n", dwoff, *value);
    }
    return res;
}

// Indexed register spaces as usdr_reg_wr32() of the kernel driver
static int veri_vreg_wr32(verilator_dev_t* d, unsigned vaddr, uint32_t value)
{
    for (unsigned k = 0; k < d->db.idx_regsps; k++) {
        if (vaddr >= d->db.idxreg_virt_base[k]) {
            int res = veri_reg_wr32(d, d->db.idxreg_base[k], vaddr - d->db.idxreg_virt_base[k]);
            return res ? res : veri_reg_wr32(d, d->db.idxreg_base[k] + 1, value);
        }
    }
    return veri_reg_wr32(d, vaddr, value);
}

static int veri_vreg_wr64(verilator_dev_t* d, unsigned vaddr, uint32_t hi, uint32_t lo)
{
    for (unsigned k = 0; k < d->db.idx_regsps; k++) {
        if (vaddr >= d->db.idxreg_virt_base[k]) {
            unsigned idx = vaddr - d->db.idxreg_virt_base[k];
            int res = veri_reg_wr32(d, d->db.idxreg_base[k], idx);
            res = res ? res : veri_reg_wr32(d, d->db.idxreg_base[k] + 1, hi);
            res = res ? res : veri_reg_wr32(d, d->db.idxreg_base[k], idx + 1);
            res = res ? res : veri_reg_wr32(d, d->db.idxreg_base[k] + 1, lo);
            return res;
        }
    }
    return veri_reg_wr64(d, vaddr, hi, lo);
}

static int veri_reg_op(verilator_dev_t* d, unsigned ls_op_addr,
                       uint32_t* ina, size_t meminsz, const uint32_t* outa, size_t memoutsz)
{
    unsigned i;
    int res;

    if ((meminsz % 4) || (memoutsz % 4))
        return -EINVAL;

    for (unsigned k = 0; k < d->db.idx_regsps; k++) {
        if (ls_op_addr >= d->db.idxreg_virt_base[k]) {
            // Indexed register operation
            unsigned amax = ((memoutsz > meminsz) ? memoutsz : meminsz) / 4;

            for (i = 0; i < amax; i++) {
                res = veri_reg_wr32(d, d->db.idxreg_base[k],
                                    ls_op_addr - d->db.idxreg_virt_base[k] + i);
                if (res)
                    return res;

                if (i < memoutsz / 4) {
                    res = veri_reg_wr32(d, d->db.idxreg_base[k] + 1, outa[i]);
                    if (res)
                        return res;
                }
                if (i < meminsz / 4) {
                    res = veri_reg_rd32(d, d->db.idxreg_base[k] + 1, &ina[i]);
                    if (res)
                        return res;
                }
            }
            return 0;
        }
    }

    unsigned outdwsz = memoutsz / 4;
    unsigned indwsz = meminsz / 4;

    // Pairs of words at even addresses go out as one 64-bit write, as the
    // memory mapped path of the PCIe plugin does
    for (i = 0; i < outdwsz; i++) {
        if (((ls_op_addr + i) % 2 == 0) && (outdwsz - i > 1)) {
            res = veri_reg_wr64(d, ls_op_addr + i, outa[i], outa[i + 1]);
            i++;
        } else {
            res = veri_reg_wr32(d, ls_op_addr + i, outa[i]);
        }
        if (res)
            return res;
    }
    for (i = 0; i < indwsz; i++) {
        res = veri_reg_rd32(d, ls_op_addr + i, &ina[i]);
        if (res)
            return res;
    }
    return 0;
}

////////////////////////////////////////////////////////////////////////////////
// Host memory

static int veri_mem_grant(verilator_dev_t* d, uint32_t phys, uint32_t len, unsigned devflags)
{
    int res;

    pthread_mutex_lock(&d->tx_mtx);
    res = vpu_send_mmap_req32(&d->vch, phys, len, devflags);
    pthread_mutex_unlock(&d->tx_mtx);
    if (res)
        return res;

    return vll_mem_protect(&d->vchm, phys, len, devflags ? (PROT_READ | PROT_WRITE) : PROT_NONE);
}

////////////////////////////////////////////////////////////////////////////////
// Events: usdr_pcie_irq_bucket_128() of the kernel driver

static int veri_wait_event(verilator_dev_t* d, unsigned event_no, uint64_t timeout_ms, unsigned* pcnt)
{
    struct timespec ts;
    int res = 0;

    veri_deadline(&ts, timeout_ms);

    pthread_mutex_lock(&d->mtx);
    while (!d->link_error && d->irq_ev_cnt[event_no] == 0) {
        if (pthread_cond_timedwait(&d->cond, &d->mtx, &ts) == ETIMEDOUT) {
            res = -ETIMEDOUT;
            break;
        }
    }
    if (res == 0 && d->irq_ev_cnt[event_no] == 0)
        res = d->link_error;
    if (res == 0) {
        *pcnt = d->irq_ev_cnt[event_no];
        d->irq_ev_cnt[event_no] = 0;
    }
    pthread_mutex_unlock(&d->mtx);
    return res;
}

static void veri_clear_event(verilator_dev_t* d, unsigned event_no, unsigned newcnt)
{
    pthread_mutex_lock(&d->mtx);
    d->irq_ev_cnt[event_no] = newcnt;
    pthread_mutex_unlock(&d->mtx);
}

static int veri_process_bucket(verilator_dev_t* d)
{
    const uint32_t* bptr = (const uint32_t*)((uint8_t*)d->vchm.addr + PHYS_NTFY_BASE);
    unsigned i, do_cnf = ~0u;
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t ets = (uint32_t)((uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec);

    pthread_mutex_lock(&d->mtx);
    for (i = d->bucket_rptr; i < d->bucket_rptr + BUCKET_RECORDS; i++) {
        uint32_t data[4];
        unsigned event_no, flags, l;

        for (l = 0; l < 4; l++)
            data[l] = bptr[(4 * i + l) & 0x3ff];

        flags = data[0] >> 31;
        event_no = data[0] & 0x3f;

        if (flags != ((i >> 8) & 1))
            break;
        if (i % 32 == 31)
            do_cnf = (i << 1) & 0x3ff;

        USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_TRACE, "BUCKET %d: Event %d; Data: %08x_%08x_%08x_%08x\n",
                    i, event_no, data[3], data[2], data[1], data[0]);

        if (event_no >= MAX_INTERRUPTS)
            continue;

        if (event_no == 0 || event_no == 1) {
            struct event_data_log* s = &d->streaming[event_no];
            unsigned k = s->stat_wptr & (STAT_MAX_SZ - 1);

            s->stat_data[4 * k + 0] = data[1];
            s->stat_data[4 * k + 1] = data[2];
            s->stat_data[4 * k + 2] = data[3];
            s->stat_data[4 * k + 3] = ets;
            s->stat_wptr++;
        } else {
            d->rb_ev_data[event_no] = data[1];
        }
        d->irq_ev_cnt[event_no]++;
    }
    d->bucket_rptr = i & 0x1ff;
    pthread_cond_broadcast(&d->cond);
    pthread_mutex_unlock(&d->mtx);

    if (do_cnf != ~0u) {
        // Confirm the records read so far
        return veri_vreg_wr32(d, d->db.bucket_base[0] + 1, (0 << 16) | do_cnf);
    }
    return 0;
}

static void* veri_io_thread(void* obj)
{
    verilator_dev_t* d = (verilator_dev_t*)obj;
    uint32_t buffer[MAX_READ_DW];
    struct pheader hdr;
    int res = 0;

    usdr_set_thread_name("verilator");

    while (!d->terminated) {
        res = vpu_recv_pkt(&d->vch, &hdr, buffer, SIZEOF_ARRAY(buffer));
        if (res)
            break;

        switch (hdr.type) {
        case VPT_MEMORY_READ_CPLD_LAST:
        case VPT_MEMORY_READ_CPL:
            if (hdr.tag >= MAX_TAGS) {
                res = -EPROTO;
                break;
            }
            pthread_mutex_lock(&d->mtx);
            if (hdr.type == VPT_MEMORY_READ_CPLD_LAST) {
                memcpy(d->rb[hdr.tag], buffer, hdr.size - sizeof(hdr));
                d->tag_status[hdr.tag] = 0;
            } else {
                d->tag_status[hdr.tag] = -EIO;
            }
            d->tags_done |= (1u << hdr.tag);
            pthread_cond_broadcast(&d->cond);
            pthread_mutex_unlock(&d->mtx);
            break;

        case VPT_INTERRUPT_NOTIFICATON:
            res = veri_process_bucket(d);
            break;

        default:
            res = -EPROTO;
            break;
        }
        if (res)
            break;
    }

    if (!d->terminated) {
        USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_ERROR, "Link to the simulation is lost: %d\n", res);
    }

    pthread_mutex_lock(&d->mtx);
    d->link_error = (res < 0) ? res : -EPIPE;
    pthread_cond_broadcast(&d->cond);
    pthread_mutex_unlock(&d->mtx);
    return NULL;
}

////////////////////////////////////////////////////////////////////////////////
// Low level operations

static
int verilator_wrap_generic_get(lldev_t dev, int generic_op, const char** pout)
{
    verilator_dev_t* d = (verilator_dev_t*)dev;

    switch (generic_op) {
    case LLGO_DEVICE_NAME: *pout = d->name; return 0;
    case LLGO_DEVICE_UUID: *pout = (const char*)d->devid.d; return 0;
    }

    return -EINVAL;
}

static
int verilator_wrap_ls_op(lldev_t dev, subdev_t subdev,
                         unsigned ls_op, lsopaddr_t ls_op_addr,
                         size_t meminsz, void* pin,
                         size_t memoutsz, const void* pout)
{
    verilator_dev_t* d = (verilator_dev_t*)dev;
    device_bus_t* pdb = &d->db;
    unsigned cnt;
    int res;

    switch (ls_op) {
    case USDR_LSOP_HWREG:
        return veri_reg_op(d, ls_op_addr, (uint32_t*)pin, meminsz, (const uint32_t*)pout, memoutsz);

    case USDR_LSOP_SPI: {
        unsigned busno = SPIEXT_LSOP_GET_BUS(ls_op_addr);
        uint32_t spi_param;
        unsigned core, base, irq;

        if (busno >= pdb->spi_count)
            return -EINVAL;

        core = pdb->spi_core[busno];
        base = pdb->spi_base[busno];
        irq = d->spi_int_number[busno];

        if (core == SPI_CORE_32W) {
            if (((meminsz != 4) && (meminsz != 0)) || (memoutsz != 4))
                return -EINVAL;

            spi_param = *(const uint32_t*)pout;
            veri_clear_event(d, irq, 0);
            res = veri_vreg_wr32(d, base, spi_param);
        } else if (core == SPI_CORE_CFGW_CS8) {
            spi_param = spiext_make_data_reg(memoutsz, pout);
            veri_clear_event(d, irq, 0);
            res = veri_vreg_wr64(d, base - 1, SPIEXT_LSOP_GET_CFG(ls_op_addr), spi_param);
        } else {
            return -EINVAL;
        }
        if (res)
            return res;

        res = veri_wait_event(d, irq, (uint64_t)TO_LS_MS * d->timescale, &cnt);
        if (res) {
            USDR_LL_LOG(dev, "VERI", USDR_LOG_ERROR, "SPI%d: no completion event: %d\n", busno, res);
            return res;
        }

        uint32_t dw_in = d->rb_ev_data[irq];
        USDR_LL_LOG(dev, "VERI", USDR_LOG_NOTE, "SPI%d: DW=%08x => %08x\n", busno, spi_param, dw_in);

        if (meminsz) {
            if (core == SPI_CORE_32W)
                *(uint32_t*)pin = dw_in;
            else
                spiext_parse_data_reg(dw_in, meminsz, pin);
        }
        return 0;
    }
    case USDR_LSOP_I2C_DEV: {
        unsigned i2cinst = LSOP_I2C_INSTANCE(ls_op_addr);
        unsigned i2cbus = LSOP_I2C_BUSNO(ls_op_addr);
        unsigned i2caddr = LSOP_I2C_ADDR(ls_op_addr);
        unsigned base, irq, idx, lut;
        uint32_t cmd;

        if (i2cinst >= pdb->i2c_count)
            return -EINVAL;
        if (pdb->i2c_core[i2cinst] != I2C_CORE_AUTO_LUTUPD)
            return -EINVAL;

        base = pdb->i2c_base[i2cinst];
        irq = d->i2c_int_number[i2cinst];

        idx = si2c_update_lut_idx(&d->i2cc[4 * i2cinst], i2caddr, i2cbus);
        lut = si2c_get_lut(&d->i2cc[4 * i2cinst]);
        res = si2c_make_ctrl_reg(idx, (const uint8_t*)pout, memoutsz, meminsz, &cmd);
        if (res)
            return res;

        veri_clear_event(d, irq, 0);
        if (d->i2clut[i2cinst] == lut) {
            res = veri_vreg_wr32(d, base, cmd);
        } else {
            res = veri_vreg_wr64(d, base - 1, lut, cmd);
            d->i2clut[i2cinst] = lut;
        }
        if (res)
            return res;

        USDR_LL_LOG(dev, "VERI", USDR_LOG_NOTE, "I2C%d.%d.%02x: W=%d R=%d CMD=%08x LUT=%08x\n",
                    i2cinst, i2cbus, i2caddr, (int)memoutsz, (int)meminsz, cmd, lut);

        if (meminsz > 0) {
            uint8_t* di = (uint8_t*)pin;
            uint32_t dout;

            res = veri_wait_event(d, irq, (uint64_t)TO_LS_MS * d->timescale, &cnt);
            if (res) {
                USDR_LL_LOG(dev, "VERI", USDR_LOG_ERROR, "I2C%d.%d.%02x: no completion event: %d\n",
                            i2cinst, i2cbus, i2caddr, res);
                return res;
            }

            dout = d->rb_ev_data[irq];
            for (unsigned k = 0; k < meminsz && k < 4; k++)
                di[k] = (uint8_t)(dout >> (8 * k));

            USDR_LL_LOG(dev, "VERI", USDR_LOG_NOTE, "I2C%d.%d.%02x:         => %08x\n",
                        i2cinst, i2cbus, i2caddr, dout);
        }
        return 0;
    }
    case USDR_LSOP_RFFE: {
        unsigned rffeinst = LSOP_RFFE_INSTANCE(ls_op_addr);
        unsigned rffebus = LSOP_RFFE_BUSNO(ls_op_addr);
        unsigned rffesa = LSOP_RFFE_SA(ls_op_addr);
        unsigned rffereg = LSOP_RFFE_ADDR(ls_op_addr);
        unsigned base, irq;
        uint32_t cmd;

        if (rffeinst >= pdb->rffe_count)
            return -EINVAL;
        if (pdb->rffe_core[rffeinst] != RFFE_CORE_SIMPLE)
            return -EINVAL;

        base = pdb->rffe_base[rffeinst];
        irq = d->rffe_int_number[rffeinst];

        res = rffe_make_ctrl_reg(ls_op_addr, (const uint8_t*)pout, memoutsz, meminsz, &cmd);
        if (res)
            return res;

        // Only a read sequence ends with an event
        if (meminsz > 0)
            veri_clear_event(d, irq, 0);

        res = veri_vreg_wr32(d, base, cmd);
        if (res)
            return res;

        USDR_LL_LOG(dev, "VERI", USDR_LOG_NOTE, "RFFE%d.%d.%x.%02x: W=%d R=%d CMD=%08x\n",
                    rffeinst, rffebus, rffesa, rffereg, (int)memoutsz, (int)meminsz, cmd);

        if (meminsz > 0) {
            uint32_t dout;

            res = veri_wait_event(d, irq, (uint64_t)TO_LS_MS * d->timescale, &cnt);
            if (res) {
                USDR_LL_LOG(dev, "VERI", USDR_LOG_ERROR, "RFFE%d.%d.%x.%02x: no completion event: %d\n",
                            rffeinst, rffebus, rffesa, rffereg, res);
                return res;
            }

            dout = d->rb_ev_data[irq];
            USDR_LL_LOG(dev, "VERI", USDR_LOG_NOTE, "RFFE%d.%d.%x.%02x:         => %08x\n",
                        rffeinst, rffebus, rffesa, rffereg, dout);

            // No slave or a parity error in the frame read
            res = rffe_parse_rb_reg(dout, (uint8_t*)pin);
            if (res)
                return res;
        }
        return 0;
    }
    case USDR_LSOP_DRP:
        return device_bus_drp_generic_op(dev, subdev, &d->db, ls_op_addr, meminsz, pin, memoutsz, pout);
    case USDR_LSOP_GPI:
        return device_bus_gpi_generic_op(dev, subdev, &d->db, ls_op_addr, meminsz, pin, memoutsz, pout);
    case USDR_LSOP_GPO:
        return device_bus_gpo_generic_op(dev, subdev, &d->db, ls_op_addr, meminsz, pin, memoutsz, pout);
    }
    return -EOPNOTSUPP;
}

////////////////////////////////////////////////////////////////////////////////
// Streams: usdr_stream_initialize() and friends of the kernel driver

static bool veri_stream_is_tx(verilator_dev_t* d, unsigned sno)
{
    return d->stream_core[sno] == USDR_MAKE_COREID(USDR_CS_STREAM, USDR_SC_TXDMA_OLD);
}

static int veri_stream_free(verilator_dev_t* d, unsigned sno)
{
    struct stream_state* s;

    if (sno >= d->streams_count)
        return -EINVAL;

    s = &d->streams[sno];
    if (s->dma_bufs == 0)
        return 0;

    // Stop the DMA engine before the buffers go away
    if (veri_stream_is_tx(d, sno)) {
        veri_vreg_wr32(d, d->stream_cfg_base[sno] + s->dma_bufs, 0);
    } else {
        veri_vreg_wr32(d, d->stream_cfg_base[sno] + 7 * s->dma_bufs, 0);
    }

    if (!d->link_error)
        veri_mem_grant(d, s->phys, s->dma_bufs * s->dma_buf_sz, VPT_MRF_NONE);

    memset(s, 0, sizeof(*s));
    return 0;
}

static
int verilator_wrap_stream_initialize(lldev_t dev, subdev_t subdev,
                                     lowlevel_stream_params_t* params,
                                     stream_t* channel)
{
    verilator_dev_t* d = (verilator_dev_t*)dev;
    unsigned sno = params->streamno;
    struct stream_state* s;
    unsigned min_bufs, max_bufs, max_bufsz, newsz, bufsz;
    bool tx;
    int res;

    if (sno >= d->streams_count)
        return -EBADSLT;

    min_bufs = 1u << ((d->stream_cap[sno] >> 0) & 0xf);
    max_bufs = 1u << ((d->stream_cap[sno] >> 4) & 0xf);
    max_bufsz = 4096u << ((d->stream_cap[sno] >> 8) & 0xf);

    bufsz = params->block_size ? params->block_size : max_bufsz;
    if (params->buffer_count < min_bufs || params->buffer_count > max_bufs || bufsz > max_bufsz)
        return -EINVAL;

    newsz = (bufsz + SIM_PAGE_SIZE - 1) & ~(SIM_PAGE_SIZE - 1);
    if ((uint64_t)newsz * params->buffer_count > PHYS_STREAM_STEP)
        return -ENOMEM;

    tx = veri_stream_is_tx(d, sno);
    if (!tx && d->stream_core[sno] != USDR_MAKE_COREID(USDR_CS_STREAM, USDR_SC_RXDMA_BRSTN)) {
        USDR_LL_LOG(dev, "VERI", USDR_LOG_ERROR, "Unknown stream core: %08x\n", d->stream_core[sno]);
        return -EINVAL;
    }

    s = &d->streams[sno];
    if (s->dma_bufs && (s->dma_bufs != params->buffer_count || s->dma_buf_sz < newsz))
        veri_stream_free(d, sno);

    if (s->dma_bufs == 0) {
        s->dma_bufs = params->buffer_count;
        s->dma_buf_sz = newsz;
        s->phys = PHYS_STREAM_BASE + sno * PHYS_STREAM_STEP;

        // The device writes RX buffers and reads TX buffers
        res = veri_mem_grant(d, s->phys, s->dma_bufs * s->dma_buf_sz, tx ? VPT_MRF_READ : VPT_MRF_WRITE);
        if (res) {
            s->dma_bufs = 0;
            return res;
        }

        for (unsigned i = 0; i < s->dma_bufs; i++) {
            res = veri_vreg_wr32(d, d->stream_cfg_base[sno] + i, s->phys + i * s->dma_buf_sz);
            if (res)
                return res;
        }
    }

    s->cfg_bufsize = bufsz;
    s->bufavail = 0;
    s->bno = 0;
    s->oob_size = 0;
    s->oob_idx = 0;
    s->param = params->param;
    s->soft_tx_fn = params->soft_tx_commit;

    pthread_mutex_lock(&d->mtx);
    // Flush the events nobody has read; a TX stream starts with all buffers free
    d->streaming[sno].stat_rptr = d->streaming[sno].stat_wptr;
    d->irq_ev_cnt[d->stream_int_number[sno]] = tx ? s->dma_bufs : 0;
    pthread_mutex_unlock(&d->mtx);

    // Maximum buffer size of the DMA engine
    res = veri_vreg_wr32(d, d->stream_cfg_base[sno] + (tx ? 1 : 7) * s->dma_bufs, bufsz - 1);
    if (res)
        return res;

    *channel = sno;
    params->underlying_fd = -1;
    params->out_mtu_size = bufsz;

    USDR_LL_LOG(dev, "VERI", USDR_LOG_INFO, "Configured %s stream%d: %d X %d at %08x\n",
                tx ? "TX" : "RX", sno, bufsz, s->dma_bufs, s->phys);
    return 0;
}

static
int verilator_wrap_stream_deinitialize(lldev_t dev, subdev_t subdev, stream_t channel)
{
    return veri_stream_free((verilator_dev_t*)dev, channel);
}

static int veri_dma_wait_or_alloc(verilator_dev_t* d, bool rx, stream_t channel, void** buffer,
                                  void* oob_ptr, unsigned *oob_size, unsigned timeout)
{
    struct stream_state* s;
    unsigned cnt;
    int res;

    if (channel >= d->streams_count)
        return -EINVAL;
    s = &d->streams[channel];
    if (s->dma_bufs == 0)
        return -EINVAL;

    if (s->bufavail == 0) {
        struct event_data_log* el = &d->streaming[channel];
        unsigned eno = d->stream_int_number[channel];
        unsigned oob_cnt_max = oob_ptr ? sizeof(s->oob_cache) / 16 : 0;
        unsigned oobcnt = 0;
        uint64_t i, max;

        res = veri_wait_event(d, eno, (uint64_t)timeout * d->timescale, &cnt);
        if (res) {
            if (res != -ETIMEDOUT) {
                USDR_LL_LOG(&d->ll, "VERI", USDR_LOG_CRITICAL_WARNING, "STR[%d]: %s dma buffer alloc error: %d!\n",
                            channel, rx ? "recv" : "send", res);
            }
            return res;
        }

        pthread_mutex_lock(&d->mtx);
        max = el->stat_wptr;
        if (max > el->stat_rptr + cnt)
            max = el->stat_rptr + cnt;

        for (i = el->stat_rptr; i < max; i++) {
            unsigned k = el->stat_rptr & (STAT_MAX_SZ - 1);
            uint32_t r0 = el->stat_data[4 * k + 0];
            uint32_t r1 = el->stat_data[4 * k + 1];
            uint32_t r2 = el->stat_data[4 * k + 2];
            uint32_t tm = el->stat_data[4 * k + 3];

            el->stat_rptr++;
            if (oobcnt < oob_cnt_max) {
                s->oob_cache[2 * oobcnt + 0] = (((uint64_t)r1) << 32) | r0;
                s->oob_cache[2 * oobcnt + 1] = (((uint64_t)tm) << 32) | r2;
                oobcnt++;
            }
        }
        pthread_mutex_unlock(&d->mtx);

        s->oob_size = oobcnt * 16;
        s->oob_idx = 0;
        s->bufavail = cnt;
    }

    *buffer = (uint8_t*)d->vchm.addr + s->phys + s->bno * s->dma_buf_sz;

    s->bno = (s->bno + 1) & (s->dma_bufs - 1);
    s->bufavail--;

    if (oob_ptr && oob_size && *oob_size >= 2 * sizeof(uint64_t)) {
        uint64_t* oob64 = (uint64_t*)oob_ptr;
        if (s->oob_size > s->oob_idx * 16) {
            oob64[0] = s->oob_cache[2 * s->oob_idx + 0];
            oob64[1] = s->oob_cache[2 * s->oob_idx + 1];
            *oob_size = 2 * sizeof(uint64_t);
        } else {
            oob64[0] = oob64[1] = 0;
            *oob_size = 0;
        }
        s->oob_idx++;
    }

    return s->bufavail;
}

static
int verilator_wrap_recv_dma_wait(lldev_t dev, subdev_t subdev, stream_t channel, void** buffer,
                                 void* oob_ptr, unsigned *oob_size, unsigned timeout)
{
    return veri_dma_wait_or_alloc((verilator_dev_t*)dev, true, channel, buffer, oob_ptr, oob_size, timeout);
}

static
int verilator_wrap_recv_dma_release(lldev_t dev, subdev_t subdev, stream_t channel, void* buffer)
{
    verilator_dev_t* d = (verilator_dev_t*)dev;

    if (channel >= d->streams_count)
        return -EINVAL;

    return veri_vreg_wr32(d, d->stream_cnf_base[channel], 0);
}

static
int verilator_wrap_send_dma_get(lldev_t dev, subdev_t subdev, stream_t channel, void** buffer,
                                void* oob_ptr, unsigned *oob_size, unsigned timeout)
{
    return veri_dma_wait_or_alloc((verilator_dev_t*)dev, false, channel, buffer, oob_ptr, oob_size, timeout);
}

static
int verilator_wrap_send_dma_commit(lldev_t dev, subdev_t subdev, stream_t channel, void* buffer,
                                   unsigned sz, const void* oob_ptr, unsigned oob_size)
{
    verilator_dev_t* d = (verilator_dev_t*)dev;
    struct stream_state* s;

    if (channel >= d->streams_count)
        return -EINVAL;

    s = &d->streams[channel];
    if (s->cfg_bufsize < sz) {
        USDR_LL_LOG(dev, "VERI", USDR_LOG_CRITICAL_WARNING,
                    "Stream was configured with %d DMA buffer but tried to write %d!\n", s->cfg_bufsize, sz);
        return -EINVAL;
    }
    if (!s->soft_tx_fn)
        return -EINVAL;

    return s->soft_tx_fn(s->param, sz, oob_ptr, oob_size);
}

static
int verilator_wrap_await(lldev_t dev, subdev_t subdev, unsigned await_id, unsigned op,
                         void** await_inout_aux_data, unsigned timeout)
{
    return -ENOTSUP;
}

static
int verilator_wrap_recv_buf(lldev_t dev, subdev_t subdev, stream_t channel, void** buffer,
                            unsigned *expected_sz, void* oob_ptr, unsigned *oob_size, unsigned timeout)
{
    return -ENOTSUP;
}

static
int verilator_wrap_send_buf(lldev_t dev, subdev_t subdev, stream_t channel, void* buffer, unsigned sz,
                            const void* oob_ptr, unsigned oob_size, unsigned timeout)
{
    return -ENOTSUP;
}

static void veri_free(verilator_dev_t* d)
{
    d->terminated = true;

    if (d->chan_open) {
        // Wakes up the IO thread blocked in recv()
        shutdown(d->vch.fd, SHUT_RDWR);
    }
    if (d->iothread_started)
        pthread_join(d->iothread, NULL);
    if (d->chan_open)
        vll_chan_close(&d->vch);
    if (d->mem_open)
        vll_mem_close(&d->vchm);
    if (d->mtx_ready) {
        pthread_mutex_destroy(&d->tx_mtx);
        pthread_mutex_destroy(&d->mtx);
        pthread_cond_destroy(&d->cond);
    }
    free(d);
}

static
int verilator_wrap_destroy(lldev_t dev)
{
    verilator_dev_t* d = (verilator_dev_t*)dev;

    for (unsigned sno = 0; sno < d->streams_count; sno++)
        veri_stream_free(d, sno);

    if (dev->pdev)
        dev->pdev->destroy(dev->pdev);

    USDR_LL_LOG(dev, "VERI", USDR_LOG_INFO, "Device %s destroyed!\n", d->name);
    veri_free(d);
    return 0;
}

// Device operations
static
struct lowlevel_ops s_verilator_wrap_ops = {
    verilator_wrap_generic_get,
    verilator_wrap_ls_op,
    verilator_wrap_stream_initialize,
    verilator_wrap_stream_deinitialize,
    verilator_wrap_recv_dma_wait,
    verilator_wrap_recv_dma_release,
    verilator_wrap_send_dma_get,
    verilator_wrap_send_dma_commit,
    verilator_wrap_recv_buf,
    verilator_wrap_send_buf,
    verilator_wrap_await,
    verilator_wrap_destroy,
};

////////////////////////////////////////////////////////////////////////////////
// Factory functions

static
const char* verilator_wrap_plugin_info_str(unsigned iparam) {
    switch (iparam) {
    case LLPI_NAME_STR: return "verilator";
    case LLPI_DESCRIPTION_STR: return "Gateware simulation (Verilator) bridge";
    }
    return NULL;
}

struct verilator_params {
    const char* sock;
    bool explicit_bus;
    unsigned timescale;
};

// -ENODEV: the connection string asks for another transport
static int verilator_params_parse(unsigned pcount, const char** devparam, const char** devval,
                                  struct verilator_params* vp)
{
    const char* env = getenv("USDR_VERILATOR_SOCK");

    vp->sock = (env && *env) ? env : "verilator.sock";
    vp->explicit_bus = false;
    vp->timescale = DEF_TIMESCALE;

    for (unsigned k = 0; k < pcount; k++) {
        const char* val = devval[k];
        if (!devparam[k] || !val)
            continue;

        if (strcmp(devparam[k], "bus") == 0) {
            if (strncmp(val, "verilator", 9) != 0 || (val[9] != 0 && val[9] != '/'))
                return -ENODEV;

            vp->explicit_bus = true;
            if (val[9] == '/' && val[10] != 0)
                vp->sock = val + 10;
        } else if (strcmp(devparam[k], "timescale") == 0) {
            int t = atoi(val);
            if (t > 0)
                vp->timescale = t;
        }
    }
    return 0;
}

static
int verilator_wrap_plugin_discovery(unsigned pcount, const char** filterparams,
                                    const char** filtervals,
                                    unsigned maxbuf, char* outarray)
{
    struct verilator_params vp;
    struct stat st;
    int res = verilator_params_parse(pcount, filterparams, filtervals, &vp);
    if (res)
        return res;

    // Do not connect: a connection starts a simulation session
    if (stat(vp.sock, &st) || !S_ISSOCK(st.st_mode))
        return -ENODEV;

    int l = snprintf(outarray, maxbuf, "bus=verilator/%s\n", vp.sock);
    if (l < 0 || (unsigned)l >= maxbuf)
        return -ENOMEM;

    return 1;
}

static
int verilator_wrap_plugin_create(unsigned pcount, const char** devparam,
                                 const char** devval, lldev_t* odev,
                                 UNUSED unsigned vidpid, UNUSED void* webops, UNUSED uintptr_t param)
{
    struct verilator_params vp;
    verilator_dev_t* dev;
    struct pheader phvu;
    device_id_t did;
    uint64_t tmp;
    char mmapfile[256];
    int res;

    res = verilator_params_parse(pcount, devparam, devval, &vp);
    if (res)
        return res;

    dev = (verilator_dev_t*)calloc(1, sizeof(verilator_dev_t));
    if (dev == NULL)
        return -ENOMEM;

    dev->ll.ops = &s_verilator_wrap_ops;
    dev->timescale = vp.timescale;
    snprintf(dev->name, sizeof(dev->name), "verilator/%s", vp.sock);

    pthread_mutex_init(&dev->tx_mtx, NULL);
    pthread_mutex_init(&dev->mtx, NULL);
    pthread_cond_init(&dev->cond, NULL);
    dev->mtx_ready = true;

    res = vll_chan_connect(&dev->vch, vp.sock);
    if (res) {
        USDR_LOG("VERI", vp.explicit_bus ? USDR_LOG_CRITICAL_WARNING : USDR_LOG_DEBUG,
                 "Unable to connect to the simulation daemon at `%s`: error %d\n", vp.sock, res);
        res = -ENODEV;
        goto fail;
    }
    dev->chan_open = true;

    snprintf(mmapfile, sizeof(mmapfile), "%s.mmap", vp.sock);
    res = vll_mem_open(&dev->vchm, mmapfile, MMAP_SIZE);
    if (res) {
        USDR_LOG("VERI", USDR_LOG_CRITICAL_WARNING, "Unable to map host memory file `%s`: error %d\n", mmapfile, res);
        goto fail;
    }
    dev->mem_open = true;

    // The daemon introduces the device first
    res = vpu_recv_pkt(&dev->vch, &phvu, (uint32_t*)&did.d, sizeof(did) / sizeof(uint32_t));
    if (res == 0 && (phvu.type != VPT_GET_UUID || phvu.size != sizeof(did) + sizeof(phvu)))
        res = -EPROTO;
    if (res) {
        USDR_LOG("VERI", USDR_LOG_CRITICAL_WARNING, "No device identifier from the simulation daemon: error %d\n", res);
        goto fail;
    }

    dev->devid = did;
    USDR_LOG("VERI", USDR_LOG_INFO, "Connected to simulation %s, device %s, timeouts x%d\n",
             dev->name, usdr_device_id_to_str(did), dev->timescale);

    // The device factory may read registers already (hardware revision)
    res = pthread_create(&dev->iothread, NULL, veri_io_thread, dev);
    if (res) {
        res = -res;
        goto fail;
    }
    dev->iothread_started = true;

    res = usdr_device_create(&dev->ll, did);
    if (res) {
        USDR_LL_LOG(&dev->ll, "VERI", USDR_LOG_ERROR,
                    "Unable to find device spec for %s, uuid %s! Update software!\n",
                    dev->name, usdr_device_id_to_str(did));
        goto fail;
    }

    res = device_bus_init(dev->ll.pdev, &dev->db);
    if (res) {
        USDR_LL_LOG(&dev->ll, "VERI", USDR_LOG_ERROR,
                    "Unable to initialize bus parameters for the device %s!\n", dev->name);
        goto fail_dev;
    }
    if (dev->db.bucket_count != 1) {
        USDR_LL_LOG(&dev->ll, "VERI", USDR_LOG_ERROR, "Broken device description: no bucket!\n");
        res = -ENOSPC;
        goto fail_dev;
    }

    dev->streams_count = dev->db.srx_count + dev->db.stx_count;
    memcpy(dev->stream_cnf_base, dev->db.srx_base, dev->db.srx_count * sizeof(unsigned));
    memcpy(dev->stream_cnf_base + dev->db.srx_count, dev->db.stx_base, dev->db.stx_count * sizeof(unsigned));
    memcpy(dev->stream_cfg_base, dev->db.srx_cfg_base, dev->db.srx_count * sizeof(unsigned));
    memcpy(dev->stream_cfg_base + dev->db.srx_count, dev->db.stx_cfg_base, dev->db.stx_count * sizeof(unsigned));
    memcpy(dev->stream_core, dev->db.srx_core, dev->db.srx_count * sizeof(unsigned));
    memcpy(dev->stream_core + dev->db.srx_count, dev->db.stx_core, dev->db.stx_count * sizeof(unsigned));

    struct device_params {
        const char* path;
        unsigned *store;
        unsigned count;
    } bii[] = {
    { DNLLFP_IRQ(DN_BUS_SPI, "%d"), dev->spi_int_number, dev->db.spi_count },
    { DNLLFP_IRQ(DN_BUS_I2C, "%d"), dev->i2c_int_number, dev->db.i2c_count },
    { DNLLFP_IRQ(DN_BUS_RFFE, "%d"), dev->rffe_int_number, dev->db.rffe_count },
    { DNLLFP_IRQ(DN_SRX, "%d"), dev->stream_int_number, dev->db.srx_count },
    { DNLLFP_IRQ(DN_STX, "%d"), dev->stream_int_number + dev->db.srx_count, dev->db.stx_count },
    { DNLLFP_NAME(DN_SRX, "%d", DNP_DMACAP), dev->stream_cap, dev->db.srx_count },
    { DNLLFP_NAME(DN_STX, "%d", DNP_DMACAP), dev->stream_cap + dev->db.srx_count, dev->db.stx_count },
    };
    for (unsigned i = 0; i < SIZEOF_ARRAY(bii); i++) {
        for (unsigned j = 0; j < bii[i].count; j++) {
            char buffer[32];

            snprintf(buffer, sizeof(buffer), bii[i].path, j);
            res = usdr_device_vfs_obj_val_get_u64(dev->ll.pdev, buffer, &tmp);
            if (res)
                goto fail_dev;
            if (i < 5 && tmp >= MAX_INTERRUPTS) {
                res = -EINVAL;
                goto fail_dev;
            }
            bii[i].store[j] = (unsigned)tmp;
        }
    }

    res = usdr_device_vfs_obj_val_get_u64(dev->ll.pdev, DNLLFP_BASE(DNP_IRQ, "0"), &tmp);
    if (res)
        goto fail_dev;
    unsigned interrupt_base = (unsigned)tmp;

    // Notification bucket 0: one page of 256 records. All ones, so that the
    // toggle bit of the first valid record is seen as a change.
    res = veri_mem_grant(dev, PHYS_NTFY_BASE, SIM_PAGE_SIZE, VPT_MRF_WRITE);
    if (res)
        goto fail_dev;
    memset((uint8_t*)dev->vchm.addr + PHYS_NTFY_BASE, -1, SIM_PAGE_SIZE);

    // Writing the address resets the record counter of the bucket
    res = veri_vreg_wr32(dev, dev->db.bucket_base[0], PHYS_NTFY_BASE | 0);
    res = res ? res : veri_vreg_wr32(dev, dev->db.bucket_base[0] + 1, 0 << 16);

    // All events report to bucket 0 through interrupt 0
    for (unsigned i = 0; i < 32 && !res; i++)
        res = veri_vreg_wr32(dev, interrupt_base, i | (0 << 8) | (1 << 16) | (0 << 20));
    if (res)
        goto fail_dev;

    res = dev->ll.pdev->initialize(dev->ll.pdev, pcount, devparam, devval);
    if (res) {
        USDR_LL_LOG(&dev->ll, "VERI", USDR_LOG_ERROR, "Unable to initialize device, error %d\n", res);
        goto fail_dev;
    }

    *odev = &dev->ll;
    return 0;

fail_dev:
    if (dev->ll.pdev)
        dev->ll.pdev->destroy(dev->ll.pdev);
fail:
    veri_free(dev);
    return res;
}

// Factory operations
static const
struct lowlevel_plugin s_verilator_wrap_plugin = {
    verilator_wrap_plugin_info_str,
    verilator_wrap_plugin_discovery,
    verilator_wrap_plugin_create,
};


const struct lowlevel_plugin *verilator_wrap_register()
{
    USDR_LOG("VERI", USDR_LOG_INFO, "Verilator bridge registered!\n");

    return &s_verilator_wrap_plugin;
}
