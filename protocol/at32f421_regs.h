/* SPDX-License-Identifier: MIT */
/*
 * AT32F421 1-Wire bridge register map, protocol version 0x08.
 *
 * This header is shared by the Linux w1 master driver and the userspace
 * 1wirefs daemon.  Keep it in sync with the firmware's src/manager.h.
 */
#ifndef AT32F421_REGS_H
#define AT32F421_REGS_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#define AT32_I2C_ADDR               0x42u
#define AT32_MAP_VERSION            0x08u
#define AT32_MAP_SIZE               256u

/* Main register map (bank 0). */
#define REG_MAGIC                   0x00u
#define REG_VERSION                 0x01u
#define REG_FLAGS                   0x02u
#define REG_DEVICES                 0x03u
#define REG_DS18B20                 0x04u
#define REG_ERROR                   0x05u
#define REG_CYCLE_L                 0x06u
#define REG_CYCLE_H                 0x07u
#define REG_SEQ                     0x08u
#define REG_FRAMES                  0x09u
#define REG_HEALTH                  0x0Du
#define REG_ERR_BUS                 0x0Eu
#define REG_SPEED                   0x0Fu
#define REG_TEMP                    0x10u
#define REG_TEMP_STATUS             0x30u
#define REG_EEPROM                  0x40u
#define REG_EEPROM_STATUS           0x48u
#define REG_BANK                    0x4Bu
#define REG_CMD                     0x60u
#define REG_SELECTED                0x61u
#define REG_FAULT                   0x62u
#define REG_MAP_CRC_L               0x63u
#define REG_MAP_CRC_H               0x64u
#define REG_MGR                     0x65u
#define REG_RTC_UNIX                0x53u
#define REG_SCRATCH                 0x70u
#define REG_ROMS                    0x80u

/* Raw 1-Wire mailbox, selected by REG_BANK = 1. */
#define REG_RAW_BASE                0x40u
#define REG_RAW_CTRL                0x40u
#define REG_RAW_FLAGS               0x41u
#define REG_RAW_TX_LEN              0x42u
#define REG_RAW_RX_LEN              0x43u
#define REG_RAW_PULLUP_L            0x44u
#define REG_RAW_PULLUP_H            0x45u
#define REG_RAW_STATUS              0x46u
#define REG_RAW_TX                  0x4Cu
#define REG_RAW_TX_MAX              20u
#define REG_RAW_RX                  0x60u
#define REG_RAW_RX_MAX              32u
#define REG_RAW_MB_SIZE             64u

#define MB_CTRL_START               0x01u
#define MB_CTRL_STRONG              0x02u
#define MB_CTRL_NO_RESET            0x04u
#define MB_CTRL_RESET_ONLY          0x08u
#define MB_CTRL_PULLUP_ONLY         0x10u
#define MB_CTRL_SEARCH              0x20u
#define MB_CTRL_TOUCH               0x40u
#define MB_CTRL_RESET_AFTER         0x80u

#define MB_FLAG_BUSY                0x01u
#define MB_FLAG_DONE                0x02u
#define MB_FLAG_ERROR               0x04u
#define MB_FLAG_PRESENCE            0x08u
#define MB_FLAG_STRONG              0x10u
#define MB_FLAG_NO_PRESENCE         0x20u

/* REG_CMD values. */
#define CMD_RESCAN                  1u
#define CMD_REREAD_EEPROM           2u
#define CMD_CLEAR_COUNTERS          3u
#define CMD_PAUSE                   4u
#define CMD_RESUME                  5u
#define CMD_SYSTEM_RESET            6u
#define CMD_CLEAR_STALL             7u
#define CMD_CLEAR_LOG               8u
#define CMD_EEPROM_WRITE            9u
#define CMD_PIO_READ                10u
#define CMD_PIO_WRITE               11u

/* REG_FLAGS bits. */
#define FLAG_SEARCH_DONE            0x01u
#define FLAG_SEARCH_ERROR           0x02u
#define FLAG_BUSY                   0x04u
#define FLAG_SNAPSHOT               0x08u
#define FLAG_EEPROM_OK              0x10u
#define FLAG_TEMP_ERROR             0x20u
#define FLAG_BUS_PARASITE           0x40u
#define FLAG_EEPROM_WRITE           0x80u

/* REG_HEALTH bits. */
#define HEALTH_BUSERR               0x01u
#define HEALTH_ARLOST               0x02u
#define HEALTH_OUF                  0x04u
#define HEALTH_SDA_STUCK            0x08u
#define HEALTH_RECOVERED            0x10u
#define HEALTH_RECOVERY_FAILED      0x20u
#define HEALTH_WDT_RESET            0x40u
#define HEALTH_SW_RESET             0x80u

/* ow_status_t values, mirrored in the raw mailbox status register. */
#define OW_OK                       0u
#define OW_BUSY                     1u
#define OW_NO_PRESENCE              2u
#define OW_CRC_ERROR                3u
#define OW_PARAM                    4u
#define OW_BUS_ERROR                5u
#define OW_END                      6u
#define OW_TIMEOUT                  7u

#define AT32_DEV_MAX                16u

/* I2C bank selector values (REG_BANK, 0x4B). */
#define AT32_BANK_MAP               0u
#define AT32_BANK_RAW               1u
#define AT32_BANK_SCRATCH           2u

/* Bank 2: full DS18B20 scratchpad cache, in DS18B20 order. */
#define AT32_SCRATCH_STRIDE         9u
#define AT32_SCRATCH_BANK_SIZE      (AT32_DEV_MAX * AT32_SCRATCH_STRIDE)
#define AT32_SCRATCH_BANK_CRC_L     (AT32_SCRATCH_BANK_SIZE + 0u)
#define AT32_SCRATCH_BANK_CRC_H     (AT32_SCRATCH_BANK_SIZE + 1u)
#define AT32_SCRATCH_BANK_VALID_L   (AT32_SCRATCH_BANK_SIZE + 2u)
#define AT32_SCRATCH_BANK_VALID_H   (AT32_SCRATCH_BANK_SIZE + 3u)
#define AT32_SCRATCH_BANK_CYCLE_L   (AT32_SCRATCH_BANK_SIZE + 4u)
#define AT32_SCRATCH_BANK_CYCLE_H   (AT32_SCRATCH_BANK_SIZE + 5u)
#define AT32_SCRATCH_BANK_TOTAL     (AT32_SCRATCH_BANK_SIZE + 6u)

#define AT32_FAMILY_DS18B20         0x28u
#define AT32_FAMILY_DS2431          0x2Du
#define AT32_FAMILY_DS2413          0x3Au

/* Byte ranges excluded from the published map CRC-16/CCITT-FALSE.  The host
 * must treat these as zero when validating the map. */
static inline bool at32_map_crc_skip(uint32_t i)
{
    return (i == REG_FLAGS) || (i == REG_SEQ) || (i == REG_BANK) ||
           ((i >= REG_FRAMES) && (i <= REG_SPEED)) ||
           ((i >= REG_CMD) && (i <= 0x6Fu)) ||
           ((i >= 0x49u) && (i <= 0x4Au)) ||
           ((i >= 0x4Cu) && (i <= 0x4Du)) ||
           ((i >= 0x4Eu) && (i <= 0x4Fu)) ||
           ((i >= 0x50u) && (i <= 0x52u)) ||
           ((i >= 0x5Cu) && (i <= 0x5Fu)) ||
           ((i >= 0x53u) && (i <= 0x5Bu)) ||
           ((i >= 0x79u) && (i <= 0x7Fu));
}

static inline uint16_t at32_crc16_ccitt(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0xFFFFu;

    for (uint32_t i = 0u; i < len; i++) {
        if (at32_map_crc_skip(i)) {
            continue;
        }
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                  : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

#endif /* AT32F421_REGS_H */
