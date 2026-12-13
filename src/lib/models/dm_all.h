// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

/**
 * @file dm_all.h
 * @brief Umbrella header of the uSDR host library public API.
 *
 * @mainpage uSDR host library
 *
 * Host side interface for the uSDR, xSDR and dSDR software defined radio
 * boards over USB and PCIe.
 *
 * | Header            | Contents                                            |
 * |-------------------|-----------------------------------------------------|
 * | dm_dev.h          | discovery, open/close, parameter tree               |
 * | dm_rate.h         | sample rate                                         |
 * | dm_sdr.h          | frequency, gain, bandwidth and RF path helpers      |
 * | dm_stream.h       | RX/TX sample streams                                |
 * | usdr_logging.h    | log level and log sink                              |
 *
 * Functions return 0 on success and a negative @c errno value on failure,
 * except the few documented to return a count or a file descriptor.
 *
 * @par Minimal receiver
 * @code
 * #include <dm_all.h>
 *
 * pdm_dev_t dev;
 * pusdr_dms_t rx = NULL;
 * usdr_dms_nfo_t nfo = {0};
 * usdr_dms_recv_nfo_t rnfo;
 * int res;
 *
 * res = usdr_dmd_create_string("", &dev);                 // first device found
 * if (res) return res;
 *
 * res = usdr_dmr_rate_set(dev, NULL, 4000000);            // 4 Msps
 * res = res ? res : usdr_dms_create(dev, "/ll/srx/0", "ci16", 0x1, 4096, &rx);
 * res = res ? res : usdr_dms_info(rx, &nfo);
 * res = res ? res : usdr_dmsdr_set_frequency(dev, "/dm/sdr/0/rx/frequency", 915000000);
 * res = res ? res : usdr_dmsdr_set_gain(dev, "/dm/sdr/0/rx/gain", 15);
 * if (res) goto out;
 *
 * void* buf;                                              // one channel,
 * if (posix_memalign(&buf, 64, nfo.pktbszie)) goto out;   // 64-byte aligned
 *
 * res = usdr_dms_sync(dev, "off", 1, &rx);
 * res = res ? res : usdr_dms_op(rx, USDR_DMS_START, 0);
 * res = res ? res : usdr_dms_sync(dev, "none", 1, &rx);
 *
 * while (res == 0) {
 *     res = usdr_dms_recv(rx, &buf, 1000, &rnfo);
 *     // nfo.pktsyms complex int16 samples in buf, first one at rnfo.fsymtime
 * }
 *
 * usdr_dms_op(rx, USDR_DMS_STOP, 0);
 * free(buf);
 * out:
 * if (rx) usdr_dms_destroy(rx);
 * usdr_dmd_close(dev);
 * @endcode
 * tools/usdr_dm_create.c is a complete RX/TX example.
 */
#include "dm_dev.h"
#include "dm_rate.h"
#include "dm_sdr.h"
#include "dm_stream.h"

#include <usdr_logging.h>
