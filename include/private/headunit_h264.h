/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Bardia Moshiri <bardia@furilabs.com>
 */

#ifndef HEADUNIT_H264_H
#define HEADUNIT_H264_H

#include <stddef.h>
#include <stdint.h>

/**
 * Copy SPS and PPS NAL units, including Annex B start codes, into a buffer.
 *
 * @param data Access unit
 * @param len Access unit length
 * @param out Output buffer (must not overlap input)
 * @param outcap Output capacity
 * @return Number of bytes copied
 */
size_t
headunit_h264_extract_config(const uint8_t *data, size_t len, uint8_t *out, size_t outcap);

/**
 * Check for an IDR NAL unit in an Annex B access unit.
 *
 * @param data Access unit
 * @param len Access unit length
 * @return Nonzero if IDR is present
 */
int
headunit_h264_has_idr(const uint8_t *data, size_t len);

/**
 * Check for both SPS and PPS NAL units in an Annex B access unit.
 *
 * @param data Access unit
 * @param len Access unit length
 * @return Nonzero if both are present
 */
int
headunit_h264_has_decoder_config(const uint8_t *data, size_t len);

/**
 * Check for IDR, SPS and PPS NAL units in one scan.
 *
 * @param data Access unit
 * @param len Access unit length
 * @return Nonzero if all three are present
 */
int
headunit_h264_has_idr_with_config(const uint8_t *data, size_t len);

#endif
