/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _QCOM_HV_HAPTICS_RICHTAP_H_
#define _QCOM_HV_HAPTICS_RICHTAP_H_

#include <linux/ioctl.h>
#include <linux/types.h>

#define RICHTAP_DEVICE_NAME     "aac_richtap_dev"

#define RICHTAP_IOC_MAGIC       'R'
#define RICHTAP_GET_HWINFO      _IO(RICHTAP_IOC_MAGIC, 0x03)
#define RICHTAP_SET_FREQ        _IO(RICHTAP_IOC_MAGIC, 0x04)
#define RICHTAP_SETTING_GAIN    _IO(RICHTAP_IOC_MAGIC, 0x05)
#define RICHTAP_OFF_MODE        _IO(RICHTAP_IOC_MAGIC, 0x06)
#define RICHTAP_TIMEOUT_MODE    _IO(RICHTAP_IOC_MAGIC, 0x07)
#define RICHTAP_RAM_MODE        _IO(RICHTAP_IOC_MAGIC, 0x08)
#define RICHTAP_RTP_MODE        _IO(RICHTAP_IOC_MAGIC, 0x09)
#define RICHTAP_STREAM_MODE     _IO(RICHTAP_IOC_MAGIC, 0x0A)
#define RICHTAP_UPDATE_RAM      _IO(RICHTAP_IOC_MAGIC, 0x10)
#define RICHTAP_GET_F0          _IO(RICHTAP_IOC_MAGIC, 0x11)
#define RICHTAP_STOP_MODE       _IO(RICHTAP_IOC_MAGIC, 0x13)
#define RICHTAP_DEBUG_INFO      _IO(RICHTAP_IOC_MAGIC, 0x18)

#define RICHTAP_MMAP_BUF_SIZE   1000
#define RICHTAP_MMAP_PAGE_ORDER 2
#define RICHTAP_MMAP_BUF_SUM    16

enum {
	MMAP_BUF_DATA_VALID = 0x55,
	MMAP_BUF_DATA_FINISHED = 0xAA,
	MMAP_BUF_DATA_INVALID = 0xFF,
};

#pragma pack(4)
struct mmap_buf_format {
	uint8_t status;
	uint8_t bit;
	int16_t length;
	uint32_t reserve;
	struct mmap_buf_format *kernel_next;
	struct mmap_buf_format *user_next;
	uint8_t data[RICHTAP_MMAP_BUF_SIZE];
};
#pragma pack()

#endif /* _QCOM_HV_HAPTICS_RICHTAP_H_ */
