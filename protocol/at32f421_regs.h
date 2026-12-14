/* SPDX-License-Identifier: MIT */
/*
 * AT32F421 1-Wire bridge wire protocol, version 0x08.
 *
 * This file is the single source of truth for the register map, raw mailbox,
 * status bits, bank layout, device families and the pure map helpers.  The
 * firmware and the Linux consumer (driver, 1wirefs, host tests) vendor the
 * same bytes; CI compares the two copies with cmp.
 *
 * Keep it free of firmware internals and of kernel-only APIs.
 */
#ifndef AT32F421_REGS_H
#define AT32F421_REGS_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

/* I2C slave address.  I2C_ADDR7 is the firmware name, AT32_I2C_ADDR the name
 * used by the Linux ABI. */
#define I2C_ADDR7                   0x42u
#define AT32_I2C_ADDR               I2C_ADDR7

/* Register-map version and size.  AT32_MAP_VERSION stays numeric because the
 * HIL's simple #define reader does not resolve macro aliases. */
#define BRIDGE_MAP_VERSION          0x08u
#define AT32_MAP_VERSION            0x08u
#define REG_MAP_SIZE                256u
#define AT32_MAP_SIZE               REG_MAP_SIZE

/* A consumer accepts a map whose version is at least AT32_MAP_VERSION_MIN.
 * AT32_MAP_VERSION is the version this build knows how to speak; the minimum
 * is the oldest map still supported so a newer firmware and an older consumer
 * can coexist.  Keep this in sync with protocol/README.md. */
#define AT32_MAP_VERSION_MIN        0x08u

static inline bool at32_map_version_compatible(uint8_t version)
{
    return version >= AT32_MAP_VERSION_MIN;
}

/* Main register map (bank 0). */
#define REG_MAGIC                   0x00u
#define REG_MAGIC_VALUE             0x5Au   /* sanity byte stored in REG_MAGIC */
#define REG_VERSION                 0x01u
#define REG_FLAGS                   0x02u
#define REG_DEVICES                 0x03u
#define REG_DS18B20                 0x04u
#define REG_ERROR                   0x05u
#define REG_CYCLE_L                 0x06u
#define REG_CYCLE_H                 0x07u
#define REG_SEQ                     0x08u
#define REG_FRAMES                  0x09u   /* 0x09..0x0C, 32-bit LE */
#define REG_HEALTH                  0x0Du
#define REG_ERR_BUS                 0x0Eu
#define REG_SPEED                   0x0Fu
#define REG_TEMP                    0x10u
#define REG_TEMP_STATUS             0x30u
#define REG_EEPROM                  0x40u
#define REG_EEPROM_STATUS           0x48u
#define REG_CMD                     0x60u
#define REG_SELECTED                0x61u
#define REG_FAULT                   0x62u
#define REG_MAP_CRC_L               0x63u
#define REG_MAP_CRC_H               0x64u
#define REG_MGR                     0x65u
#define REG_STALL                   0x66u   /* publish phase 0 max, us */
#define REG_STALL_STATE             0x67u   /* publish phase 1 max, us */
#define REG_STALL_P2                0x68u   /* publish phase 2 max, us */
#define REG_STALL_AVG               0x69u   /* publish phase 0/1/2 averages, us */
#define REG_DIAG_CRC_FFFF           0x6Cu   /* long reads stopped before byte 250 */
#define REG_DIAG_BUSY               0x6Du   /* tx_index of the last early STOP */
#define REG_DIAG_ACK                0x6Eu   /* reads decoded as writes (>8 bytes) */
#define REG_DIAG_REASON             0x6Fu   /* transmit underruns (OUF) */
#define REG_DIAG_GATE               0x49u   /* STOPF refused mid-transmit (live) */
#define REG_DIAG_GATE_POS           0x4Au   /* tx_index at the last refusal (live) */
#define REG_DIAG_START              0x4Cu   /* STARTF while a frame was open */
#define REG_DIAG_BUS                0x4Du   /* BUSERR while a frame was open */
#define REG_DIAG_EARLY_NACK         0x4Eu   /* ACKFAIL before the last map byte */
#define REG_DIAG_EARLY_NACK_POS     0x4Fu   /* tx_index of the last early NACK */
#define REG_DIAG_ABORT              0x50u   /* hardware frame aborts */
#define REG_DIAG_ABORT_POS          0x51u   /* tx_index of the last hardware abort */
#define REG_DIAG_NACK_POS           0x52u   /* tx_index of the last early NACK */
/* Live diagnostics for the ow_active / freeze investigation.  0x5C..0x5F are
 * free; 0x70..0x78 is the 9-byte scratchpad, so these must not live there. */
#define REG_DIAG_OW_STATE           0x5Cu   /* b0 ow_active, b1 forced_pullup, b2..b5 fault */
#define REG_DIAG_OW_REPROG          0x5Du   /* TMR1 reprogrammed while ow_active, sat. */
#define REG_DIAG_OW_PHASE           0x5Eu   /* low nibble sensor.phase, high sensor.stage */
#define REG_DIAG_MGR                0x5Fu   /* low nibble started flags, high read_dev */
#define REG_DIAG_OW_MGR             0x5Fu   /* bridge-viz name for the same byte */
#define REG_RTC_UNIX                0x53u   /* 0x53..0x56, Unix seconds, writable */
#define REG_RTC_STATUS              0x57u
#define REG_LOG_OFFSET              0x58u   /* writable byte offset into event log */
#define REG_LOG_DATA                0x59u   /* 0x59..0x5B, three-byte log window */
#define REG_MAX_STEP                0x79u   /* worst manager_poll, us, 16-bit LE */
#define REG_MAX_STEP_H              0x7Au
#define REG_MAX_STATE               0x7Bu   /* manager state of that call */
#define REG_OUF_POS                 0x7Cu   /* tx_index when an underrun hit */
#define REG_OUF_PTR                 0x7Du   /* reg_ptr at that moment */
#define REG_EEP_START               0x7Eu   /* worst ds2431_read_start, us */
#define REG_EEP_POLL                0x7Fu   /* worst ds2431_read_poll, us */
#define REG_SCRATCH                 0x70u
#define REG_ROMS                    0x80u

/* Raw 1-Wire mailbox, visible in bank 1.  REG_BANK lives in the otherwise
 * reserved byte 0x4B; when it is 1, addresses 0x40..0x7F are the mailbox
 * instead of the published snapshot.  The mailbox is deliberately small and
 * single-outstanding: a host writes the request, polls MB_FLAGS, then reads
 * the reply.  TX is 20 bytes (REG_RAW_TX_MAX) and RX is 32 bytes (the engine
 * limit is 32). */
#define REG_BANK                    0x4Bu
#define REG_RAW_BASE                0x40u
#define REG_RAW_CTRL                0x40u
#define REG_RAW_FLAGS               0x41u
#define REG_RAW_TX_LEN              0x42u
#define REG_RAW_RX_LEN              0x43u
#define REG_RAW_PULLUP_L            0x44u
#define REG_RAW_PULLUP_H            0x45u
#define REG_RAW_STATUS              0x46u
#define REG_RAW_TX                  0x4Cu   /* 0x4B is REG_BANK, so TX starts after it */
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

/* REG_FLAGS bits. */
#define FLAG_SEARCH_DONE            0x01u
#define FLAG_SEARCH_ERROR           0x02u
#define FLAG_BUSY                   0x04u
#define FLAG_SNAPSHOT               0x08u
#define FLAG_EEPROM_OK              0x10u
#define FLAG_TEMP_ERROR             0x20u
#define FLAG_BUS_PARASITE           0x40u
#define FLAG_EEPROM_WRITE           0x80u   /* last CMD_EEPROM_WRITE succeeded */

/* REG_HEALTH sticky bits. b0..b2 come from I2C status flags, b3/b4 are
 * production-only recovery indicators, and b6/b7 latch WDT/software reset. */
#define HEALTH_BUSERR               0x01u
#define HEALTH_ARLOST               0x02u
#define HEALTH_OUF                  0x04u
#define HEALTH_SDA_STUCK            0x08u   /* production: SDA stuck recovery */
#define HEALTH_RECOVERED            0x10u   /* production: recovery completed */
#define HEALTH_RECOVERY_FAILED      0x20u   /* production: SCL/SDA not released */
#define HEALTH_WDT_RESET            0x40u   /* latched from CRM.WDTRSTF at boot */
#define HEALTH_SW_RESET             0x80u   /* latched from CRM.SWRSTF at boot */

/* REG_FAULT codes: one shot, applied to the next transmitted byte. */
#define FAULT_BIT_FLIP              1u
#define FAULT_STRETCH               2u      /* reserved: not reliable on this slave */
#define FAULT_SKIP_BYTE             3u
#define FAULT_EXTRA_FRAME           4u
#define FAULT_DROP_FRAME            5u
#define FAULT_CURRENT               6u      /* strong pull-up during the transfer */
#define FAULT_EDGES                 7u      /* 1-Wire burst during the transfer */
#define FAULT_STALL                 8u      /* CPU stall in the middle of a read */
#define FAULT_ABORT                 9u      /* cycle I2CEN during an active read */
#define FAULT_MGR_STALL             10u     /* force a manager watchdog stall */
#define FAULT_SYSTEM_RESET          11u     /* test RTC/log persistence across reset */
#define FAULT_UNLOCK_KEY            0xA5u
#define FAULT_UNLOCK_WINDOW_US      10000u

/* REG_CMD values. */
#define CMD_RESCAN                  1u
#define CMD_REREAD_EEPROM           2u
#define CMD_CLEAR_COUNTERS          3u
#define CMD_PAUSE                   4u
#define CMD_RESUME                  5u
#define CMD_SYSTEM_RESET            6u      /* software reset, used by host drivers */
#define CMD_CLEAR_STALL             7u
#define CMD_CLEAR_LOG               8u
#define CMD_EEPROM_WRITE            9u      /* stage 8 data + block in raw TX */
#define CMD_PIO_READ                10u     /* DS2413 PIO read; result in raw RX */
#define CMD_PIO_WRITE               11u     /* DS2413 PIO write; value in raw TX */

/* Event-log codes. */
#define EVENT_POWER_ON              1u
#define EVENT_WDT_RESET             2u
#define EVENT_SW_RESET              3u
#define EVENT_MGR_STALL             4u
#define EVENT_MGR_RECOVER           5u
#define EVENT_SYSTEM_RESET          6u
#define EVENT_I2C_FAULT             7u
#define EVENT_MGR_STALL_DETAIL      8u
#define EVENT_MGR_DMA_DETAIL        9u
#define EVENT_MGR_STATE_DETAIL      10u

#define EVENT_REASON_TIMEOUT        1u
#define EVENT_REASON_REPEAT         2u
#define EVENT_REASON_BUSERR         3u
#define EVENT_REASON_ARLOST         4u
#define EVENT_REASON_OUF            5u

#define DEV_MAX                     16u
#define AT32_DEV_MAX                DEV_MAX

/* I2C banks.  Bank 0 is the published map, bank 1 the raw mailbox, bank 2
 * the DS18B20 scratchpad cache (read-only). */
#define REG_BANK_MAP                0u
#define REG_BANK_RAW                1u
#define REG_BANK_SCRATCH            2u
#define AT32_BANK_MAP               REG_BANK_MAP
#define AT32_BANK_RAW               REG_BANK_RAW
#define AT32_BANK_SCRATCH           REG_BANK_SCRATCH

/* Bank 2 layout: 16 scratchpads in DS18B20 order, then CRC/valid/cycle. */
#define REG_SCRATCH_STRIDE          9u
#define REG_SCRATCH_BANK_SIZE       (DEV_MAX * REG_SCRATCH_STRIDE)
#define REG_SCRATCH_BANK_CRC_L      (REG_SCRATCH_BANK_SIZE + 0u)
#define REG_SCRATCH_BANK_CRC_H      (REG_SCRATCH_BANK_SIZE + 1u)
#define REG_SCRATCH_BANK_VALID_L    (REG_SCRATCH_BANK_SIZE + 2u)
#define REG_SCRATCH_BANK_VALID_H    (REG_SCRATCH_BANK_SIZE + 3u)
#define REG_SCRATCH_BANK_CYCLE_L    (REG_SCRATCH_BANK_SIZE + 4u)
#define REG_SCRATCH_BANK_CYCLE_H    (REG_SCRATCH_BANK_SIZE + 5u)
#define REG_SCRATCH_BANK_TOTAL      (REG_SCRATCH_BANK_SIZE + 6u)
#define AT32_SCRATCH_STRIDE         REG_SCRATCH_STRIDE
#define AT32_SCRATCH_BANK_SIZE      REG_SCRATCH_BANK_SIZE
#define AT32_SCRATCH_BANK_CRC_L     REG_SCRATCH_BANK_CRC_L
#define AT32_SCRATCH_BANK_CRC_H     REG_SCRATCH_BANK_CRC_H
#define AT32_SCRATCH_BANK_VALID_L   REG_SCRATCH_BANK_VALID_L
#define AT32_SCRATCH_BANK_VALID_H   REG_SCRATCH_BANK_VALID_H
#define AT32_SCRATCH_BANK_CYCLE_L   REG_SCRATCH_BANK_CYCLE_L
#define AT32_SCRATCH_BANK_CYCLE_H   REG_SCRATCH_BANK_CYCLE_H
#define AT32_SCRATCH_BANK_TOTAL     REG_SCRATCH_BANK_TOTAL

/* Bank 3: read-only bridge identity and capabilities page.  It has its own
 * magic/version/CRC so the main map v8 layout and CRC stay untouched.  Older
 * firmware clamps a write of bank 3 to bank 0, so offset 0 reads as the map
 * magic (REG_MAGIC_VALUE) instead of REG_INFO_MAGIC_VALUE. */
#define REG_BANK_INFO               3u
#define AT32_BANK_INFO              REG_BANK_INFO
#define REG_INFO_MAGIC              0x00u
#define REG_INFO_MAGIC_VALUE        0xB3u
#define REG_INFO_VERSION            0x01u
#define REG_INFO_VERSION_VALUE      0x01u
#define REG_INFO_BRIDGE_ID          0x02u
#define REG_INFO_FW_MAJOR           0x04u
#define REG_INFO_FW_MINOR           0x05u
#define REG_INFO_FW_PATCH           0x06u
#define REG_INFO_CAPS               0x08u   /* 32-bit LE, 0x08..0x0B */
#define REG_INFO_DEV_MAX            0x0Cu
#define REG_INFO_RAW_TX_MAX         0x0Du
#define REG_INFO_RAW_RX_MAX         0x0Eu
#define REG_INFO_MAP_VERSION        0x0Fu
#define REG_INFO_CRC_L              0x10u
#define REG_INFO_CRC_H              0x11u
#define REG_INFO_CRC_OFFSET         REG_INFO_CRC_L
#define REG_INFO_SIZE               0x12u

/* Bridge identifiers reported in REG_INFO_BRIDGE_ID. */
#define AT32_BRIDGE_ID_UNKNOWN      0u
#define AT32_BRIDGE_ID_AT32F421     1u

/* Capability bits reported in REG_INFO_CAPS. */
#define AT32_CAP_RAW_MAILBOX        0x00000001u
#define AT32_CAP_STRONG_PULLUP      0x00000002u
#define AT32_CAP_PARASITE           0x00000004u
#define AT32_CAP_SCRATCHPAD_BANK    0x00000008u
#define AT32_CAP_RTC                0x00000010u
#define AT32_CAP_EEPROM_WRITE       0x00000020u
#define AT32_CAP_PIO                0x00000040u
#define AT32_CAP_SEARCH             0x00000080u
#define AT32_CAP_TOUCH              0x00000100u
#define AT32_CAP_400K               0x00000200u
#define AT32_CAP_W1_MASTER          0x00000400u
#define AT32_CAP_FAULT_INJECT       0x00000800u

/* 1-Wire family codes published in the ROM table (REG_ROMS). */
#define OW_FAMILY_DS18B20           0x28u
#define OW_FAMILY_DS2431            0x2Du
#define OW_FAMILY_DS2413            0x3Au
#define AT32_FAMILY_DS18B20         OW_FAMILY_DS18B20
#define AT32_FAMILY_DS2431          OW_FAMILY_DS2431
#define AT32_FAMILY_DS2413          OW_FAMILY_DS2413

/* ow_status_t values, mirrored in the raw mailbox status register. */
#define OW_OK                       0u
#define OW_BUSY                     1u
#define OW_NO_PRESENCE              2u
#define OW_CRC_ERROR                3u
#define OW_PARAM                    4u
#define OW_BUS_ERROR                5u
#define OW_END                      6u
#define OW_TIMEOUT                  7u

/* Byte ranges excluded from the published map CRC-16/CCITT-FALSE.  The host
 * must treat these as zero when validating the map. */
static inline bool at32_map_crc_skip(uint32_t i)
{
    return (i == REG_FLAGS) || (i == REG_SEQ) || (i == REG_BANK) ||
           ((i >= REG_FRAMES) && (i <= REG_SPEED)) ||
           ((i >= REG_CMD) && (i <= REG_DIAG_REASON)) ||
           ((i >= REG_DIAG_GATE) && (i <= REG_DIAG_GATE_POS)) ||
           ((i >= REG_DIAG_START) && (i <= REG_DIAG_BUS)) ||
           ((i >= REG_DIAG_EARLY_NACK) && (i <= REG_DIAG_EARLY_NACK_POS)) ||
           ((i >= REG_DIAG_ABORT) && (i <= REG_DIAG_NACK_POS)) ||
           ((i >= REG_DIAG_OW_STATE) && (i <= REG_DIAG_MGR)) ||
           ((i >= REG_RTC_UNIX) && (i <= REG_LOG_DATA + 2u)) ||
           ((i >= REG_MAX_STEP) && (i <= REG_EEP_POLL));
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
