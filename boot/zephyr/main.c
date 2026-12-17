/*
 * Copyright (c) 2012-2014 Wind River Systems, Inc.
 * Copyright (c) 2020 Arm Limited
 * Copyright (c) 2021-2023 Nordic Semiconductor ASA
 * Copyright (c) 2025 Aerlync Labs Inc.
 * Copyright (c) 2025 Siemens Mobility GmbH
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <assert.h>
#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/usb/usb_device.h>
#include <soc.h>
#include <zephyr/linker/linker-defs.h>

#if defined(CONFIG_BOOT_DISABLE_CACHES)
#include <zephyr/cache.h>
#endif

#if defined(CONFIG_CPU_CORTEX_M)
#include <cmsis_core.h>
#endif

#include "io/io.h"
#include "target.h"

#include "bootutil/bootutil_log.h"
#include "bootutil/image.h"
#include "bootutil/bootutil.h"
#include "bootutil/boot_hooks.h"
#include "bootutil/fault_injection_hardening.h"
#include "bootutil/mcuboot_status.h"
#include "sysflash/sysflash.h"
#include "flash_map_backend/flash_map_backend.h"
#ifdef CONFIG_NRF_MCUBOOT_BOOT_REQUEST
#include <bootutil/boot_request.h>

/** Number of image slots. */
#define BOOT_REQUEST_NUM_SLOTS 2
#endif /* CONFIG_NRF_MCUBOOT_BOOT_REQUEST */

#if defined(CONFIG_BOOT_SERIAL_CDC_ACM) && defined(CONFIG_USB_DEVICE_STACK_NEXT)
#include "boot_serial/boot_serial_cdc_acm_usb_next.h"
#endif

#ifdef CONFIG_NCS_MCUBOOT_LCS_AWARE
#include <nrf_lcs/nrf_lcs.h>
#endif

#if defined(CONFIG_MCUBOOT_UUID_VID) || defined(CONFIG_MCUBOOT_UUID_CID)
#include "bootutil/mcuboot_uuid.h"
#endif /* CONFIG_MCUBOOT_UUID_VID || CONFIG_MCUBOOT_UUID_CID */

/* Check if Espressif target is supported */
#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_ESP32

#include <bootloader_init.h>
#include <esp_image_loader.h>

#define IMAGE_INDEX_0   0
#define IMAGE_INDEX_1   1

#define PRIMARY_SLOT    0
#define SECONDARY_SLOT  1

#define IMAGE0_PRIMARY_START_ADDRESS \
          DT_PROP_BY_IDX(DT_NODE_BY_PARTITION_LABEL(image_0), reg, 0)
#define IMAGE0_PRIMARY_SIZE \
          DT_PROP_BY_IDX(DT_NODE_BY_PARTITION_LABEL(image_0), reg, 1)

#define IMAGE1_PRIMARY_START_ADDRESS \
          DT_PROP_BY_IDX(DT_NODE_BY_PARTITION_LABEL(image_1), reg, 0)
#define IMAGE1_PRIMARY_SIZE \
          DT_PROP_BY_IDX(DT_NODE_BY_PARTITION_LABEL(image_1), reg, 1)

#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_ESP32 */

#ifdef CONFIG_FW_INFO
#include <fw_info.h>
#endif

#ifdef CONFIG_MCUBOOT_SERIAL
#include "boot_serial/boot_serial.h"
#include "serial_adapter/serial_adapter.h"

const struct boot_uart_funcs boot_funcs = {
    .read = console_read,
    .write = console_write
};
#endif

#if defined(CONFIG_BOOT_USB_DFU_WAIT) || defined(CONFIG_BOOT_USB_DFU_GPIO)
#include <zephyr/usb/class/usb_dfu.h>
#endif

#if CONFIG_MCUBOOT_CLEANUP_ARM_CORE
#include <arm_cleanup.h>
#endif

#if defined(CONFIG_SOC_NRF5340_CPUAPP) && CONFIG_MCUBOOT_NETWORK_CORE_IMAGE_NUMBER != -1 && \
    defined(CONFIG_PCD_APP)
#include <dfu/pcd.h>
#endif

/* CONFIG_LOG_MINIMAL is the legacy Kconfig property,
 * replaced by CONFIG_LOG_MODE_MINIMAL.
 */
#if (defined(CONFIG_LOG_MODE_MINIMAL) || defined(CONFIG_LOG_MINIMAL))
#define ZEPHYR_LOG_MODE_MINIMAL 1
#endif

/* CONFIG_LOG_IMMEDIATE is the legacy Kconfig property,
 * replaced by CONFIG_LOG_MODE_IMMEDIATE.
 */
#if (defined(CONFIG_LOG_MODE_IMMEDIATE) || defined(CONFIG_LOG_IMMEDIATE))
#define ZEPHYR_LOG_MODE_IMMEDIATE 1
#endif

#if defined(CONFIG_LOG) && !defined(ZEPHYR_LOG_MODE_IMMEDIATE) && \
    !defined(ZEPHYR_LOG_MODE_MINIMAL)
#ifdef CONFIG_LOG_PROCESS_THREAD
#warning "The log internal thread for log processing can't transfer the log"\
         "well for MCUBoot."
#else
#include <zephyr/logging/log_ctrl.h>

#define BOOT_LOG_PROCESSING_INTERVAL K_MSEC(30) /* [ms] */

/* log are processing in custom routine */
K_THREAD_STACK_DEFINE(boot_log_stack, CONFIG_MCUBOOT_LOG_THREAD_STACK_SIZE);
struct k_thread boot_log_thread;
volatile bool boot_log_stop = false;
K_SEM_DEFINE(boot_log_sem, 1, 1);

/* log processing need to be initalized by the application */
#define ZEPHYR_BOOT_LOG_START() zephyr_boot_log_start()
#define ZEPHYR_BOOT_LOG_STOP() zephyr_boot_log_stop()
#endif /* CONFIG_LOG_PROCESS_THREAD */
#else
/* synchronous log mode doesn't need to be initalized by the application */
#define ZEPHYR_BOOT_LOG_START() do { } while (false)
#define ZEPHYR_BOOT_LOG_STOP() do { } while (false)
#endif /* defined(CONFIG_LOG) && !defined(CONFIG_LOG_MODE_IMMEDIATE) && \
        * !defined(CONFIG_LOG_MODE_MINIMAL)
	*/

#if CONFIG_FPROTECT
#include <fprotect.h>
#endif

#if CONFIG_MCUBOOT_NRF_CLEANUP_PERIPHERAL
#include <nrf_cleanup.h>
#endif

#if defined(CONFIG_NCS_MCUBOOT_LOAD_PERIPHCONF) || \
    defined(CONFIG_NCS_MCUBOOT_MPCCONF_STATIC_WRITE_PROTECTION)
#include <load_ironside_se_conf.h>
#endif

#include <zephyr/linker/linker-defs.h>
#define CLEANUP_RAM_GAP_START ((int)__ramfunc_region_start)
#define CLEANUP_RAM_GAP_SIZE ((int) (__ramfunc_end - __ramfunc_region_start))

#if defined(CONFIG_NCS_MCUBOOT_DISABLE_SELF_RWX)
/* Disabling R_X has to be done while running from RAM for obvious reasons.
 * Moreover as a last step before jumping to application it must work even after
 * RAM has been cleared, therefore these operations are performed while executing from RAM.
 * RAM cleanup ommits portion of the memory where code lives.
 */
#include <hal/nrf_rramc.h>

#define RRAMC_REGION_RWX_LSB 0
#define RRAMC_REGION_RWX_WIDTH 3

#define RRAMC_REGION_NUMBER 4
#define NRF_RRAM_REGION_SIZE_UNIT 0x400
#define NRF_RRAM_REGION_ADDRESS_RESOLUTION 0x400

#if defined(CONFIG_SOC_NRF54L15_CPUAPP) || defined(CONFIG_SOC_NRF54L05_CPUAPP) ||                  \
	defined(CONFIG_SOC_NRF54L10_CPUAPP)
#define MAX_PROTECTED_REGION_SIZE (31 * 1024)
#elif defined(CONFIG_SOC_NRF54LV10A_CPUAPP) || defined(CONFIG_SOC_NRF54LC10A_CPUAPP) ||            \
    defined(CONFIG_SOC_NRF54LM20A_CPUAPP) || defined(CONFIG_SOC_NRF54LM20B_CPUAPP)
#define MAX_PROTECTED_REGION_SIZE (127 * 1024)
#elif defined(CONFIG_SOC_NRF54LS05B_CPUAPP) || defined(CONFIG_SOC_NRF54LS05A_CPUAPP)
#define MAX_PROTECTED_REGION_SIZE (1023 * 1024)
#endif

#define RRAMC_REGION_CONFIG NRF_RRAMC->REGION[RRAMC_REGION_NUMBER].CONFIG
#define RRAMC_REGION_CONFIG_H (((uint32_t)(&(RRAMC_REGION_CONFIG))) >> 16)
#define RRAMC_REGION_CONFIG_L (((uint32_t)(&(RRAMC_REGION_CONFIG))) & 0x0000fffful)

#define RRAMC_REGION_ADDRESS NRF_RRAMC->REGION[RRAMC_REGION_NUMBER].ADDRESS
#define RRAMC_REGION_ADDRESS_H (((uint32_t)(&(RRAMC_REGION_ADDRESS))) >> 16)
#define RRAMC_REGION_ADDRESS_L (((uint32_t)(&(RRAMC_REGION_ADDRESS))) & 0x0000fffful)

BUILD_ASSERT((PROTECTED_REGION_START % NRF_RRAM_REGION_ADDRESS_RESOLUTION) == 0,
	"Start of protected region is not aligned - not possible to protect");

BUILD_ASSERT((PROTECTED_REGION_SIZE % NRF_RRAM_REGION_SIZE_UNIT) == 0,
	"Size of protected region is not aligned - not possible to protect");

BUILD_ASSERT(PROTECTED_REGION_SIZE <= MAX_PROTECTED_REGION_SIZE,
    "Size of protected region is too big for protection");

#define PROTECTED_REGION_START_H ((PROTECTED_REGION_START) >> 16)
#define PROTECTED_REGION_START_L ((PROTECTED_REGION_START) & 0x0000fffful)

#endif /* CONFIG_NCS_MCUBOOT_DISABLE_SELF_RWX */

#if defined(CONFIG_NCS_MCUBOOT_MPC_LOCK_UICR)

#include <hal/nrf_mpc.h>

#define UICR_START DT_REG_ADDR(DT_NODELABEL(uicr))
#define UICR_END   (UICR_START + DT_REG_SIZE(DT_NODELABEL(uicr)))

/* General-purpose overrides, then the access-blocking ones. The rest are reserved. */
#if defined(CONFIG_SOC_NRF54L15_CPUAPP) || defined(CONFIG_SOC_NRF54L10_CPUAPP) ||                  \
    defined(CONFIG_SOC_NRF54L05_CPUAPP)
#define MPC_OVERRIDE_GENERAL_COUNT  5
#define MPC_OVERRIDE_BLOCKING_COUNT 1
#elif defined(CONFIG_SOC_NRF54LM20A_CPUAPP) || defined(CONFIG_SOC_NRF54LM20B_CPUAPP) ||            \
    defined(CONFIG_SOC_NRF54LV10A_CPUAPP) || defined(CONFIG_SOC_NRF54LC10A_CPUAPP)
#define MPC_OVERRIDE_GENERAL_COUNT  7
#define MPC_OVERRIDE_BLOCKING_COUNT 2
#else
#error "Unsupported MPC00 override layout"
#endif

#define MPC_OVERRIDE_CONFIGURABLE_COUNT (MPC_OVERRIDE_GENERAL_COUNT + MPC_OVERRIDE_BLOCKING_COUNT)

#define MPC_PERM_ALL  (NRF_MPC_PERM_READ_MASK | NRF_MPC_PERM_WRITE_MASK |                         \
                       NRF_MPC_PERM_EXECUTE_MASK | NRF_MPC_PERM_SECURE_MASK)
#define MPC_PERM_UICR (NRF_MPC_PERM_READ_MASK | NRF_MPC_PERM_SECURE_MASK)

BUILD_ASSERT((UICR_START % MPC00_OVERRIDE_GRAN) == 0 && (UICR_END % MPC00_OVERRIDE_GRAN) == 0,
             "UICR is not aligned to the MPC override granularity");

static int mpc_lock_uicr(void)
{
    const nrf_mpc_override_config_t uicr_config = { .lock = true, .enable = true };
    const nrf_mpc_override_config_t unused_config = { .lock = true };
    nrf_mpc_override_config_t config;

    nrf_mpc_override_startaddr_set(NRF_MPC00, 0, UICR_START);
    nrf_mpc_override_endaddr_set(NRF_MPC00, 0, UICR_END);
    nrf_mpc_override_perm_set(NRF_MPC00, 0, MPC_PERM_UICR);
    nrf_mpc_override_permmask_set(NRF_MPC00, 0, MPC_PERM_ALL);
    nrf_mpc_override_config_set(NRF_MPC00, 0, &uicr_config);

    /* Overlapping overrides OR their permissions, so an unlocked one could re-enable writes. */
    for (uint8_t i = 1; i < MPC_OVERRIDE_CONFIGURABLE_COUNT; i++) {
        nrf_mpc_override_config_set(NRF_MPC00, i, &unused_config);
    }

    __DSB();
    __ISB();

    /* Writes to locked overrides are ignored, so the result is read back. */
    config = nrf_mpc_override_config_get(NRF_MPC00, 0);
    if (!config.lock || !config.enable ||
        nrf_mpc_override_startaddr_get(NRF_MPC00, 0) != UICR_START ||
        nrf_mpc_override_endaddr_get(NRF_MPC00, 0) != UICR_END ||
        (nrf_mpc_override_perm_get(NRF_MPC00, 0) & MPC_PERM_ALL) != MPC_PERM_UICR ||
        (nrf_mpc_override_permmask_get(NRF_MPC00, 0) & MPC_PERM_ALL) != MPC_PERM_ALL) {
        return -EIO;
    }

    for (uint8_t i = 1; i < MPC_OVERRIDE_CONFIGURABLE_COUNT; i++) {
        config = nrf_mpc_override_config_get(NRF_MPC00, i);

        /* Access-blocking overrides may be preset locked enabled, which only removes access. */
        if (!config.lock || (config.enable && i < MPC_OVERRIDE_GENERAL_COUNT)) {
            return -EIO;
        }
    }

    return 0;
}
#endif /* CONFIG_NCS_MCUBOOT_MPC_LOCK_UICR */

BOOT_LOG_MODULE_REGISTER(mcuboot);

void os_heap_init(void);

#if defined(CONFIG_ARM)

#ifdef CONFIG_SW_VECTOR_RELAY
extern void *_vector_table_pointer;
#endif

struct arm_vector_table {
#ifdef CONFIG_CPU_CORTEX_M
    uint32_t msp;
    uint32_t reset;
#else
    uint32_t reset;
    uint32_t undef_instruction;
    uint32_t svc;
    uint32_t abort_prefetch;
    uint32_t abort_data;
    uint32_t reserved;
    uint32_t irq;
    uint32_t fiq;
#endif
};

#if defined(CONFIG_NCS_MCUBOOT_LOAD_PERIPHCONF) || \
    defined(CONFIG_NCS_MCUBOOT_MPCCONF_STATIC_WRITE_PROTECTION)
static void handle_late_fatal_error(void)
{
    if (IS_ENABLED(CONFIG_NCS_MCUBOOT_LOAD_IRONSIDE_SE_CONF_RESET_ON_ERROR)) {
        NVIC_SystemReset();
    } else {
        /* Loop forever */
        while (1)
            ;
    }
}
#endif

static void __ramfunc jump_in(struct arm_vector_table *vt)
{
#ifdef CONFIG_NCS_MCUBOOT_MPCCONF_STATIC_WRITE_PROTECTION
    int rc;

    /* Update the global domain MPC configuration to write protect the firmware being booted. */
    rc = nrf_load_mpcconf();
    if (rc) {
        handle_late_fatal_error();
    }
#endif

#ifdef CONFIG_CPU_CORTEX_M
        __set_MSP(vt->msp);
#endif

#if CONFIG_MCUBOOT_CLEANUP_ARM_CORE
#ifdef CONFIG_CPU_CORTEX_M
        __set_CONTROL(0x00); /* application will configures core on its own */
        __ISB();
#else
        /* Set mode to supervisor and A, I and F bit as described in the
         * Cortex R5 TRM */
        __asm__ volatile(
                "   mrs r0, CPSR\n"
                /* change mode bits to supervisor */
                "   bic r0, #0x1f\n"
                "   orr r0, #0x13\n"
                /* set the A, I and F bit */
                "   mov r1, #0b111\n"
                "   lsl r1, #0x6\n"
                "   orr r0, r1\n"

                "   msr CPSR, r0\n"
                ::: "r0", "r1");
#endif /* CONFIG_CPU_CORTEX_M */
#endif /* CONFIG_MCUBOOT_CLEANUP_ARM_CORE */

        __asm__ volatile (
                /* reset -> r0 */
                "   mov  r0, %0\n"
#ifdef CONFIG_MCUBOOT_CLEANUP_RAM
                /* Base to write -> r1 */
                "   mov  r1, %1\n"
                /* Size to write -> r2 */
                "   mov  r2, %2\n"
                /* Value to write -> r3 */
                "   movw r3, %5\n"
                /* gap start */
                "   mov  r4, %3\n"
                /* gap size */
                "   mov  r5, %4\n"
                /* Reduce loop runs by gap size */
                "   sub  r2, r2, r5\n"
                "clear:\n"
                "   subs r6, r4, r1\n"
                "   cbnz r6, skip_gap\n"
                "   add  r1, r5\n"
                "skip_gap:\n"
                "   str  r3, [r1]\n"
                "   add  r1, r1, #4\n"
                "   sub  r2, r2, #4\n"
                "   cbz  r2, clear_end\n"
                "   b    clear\n"
                "clear_end:\n"
                "   dsb\n"
#ifdef CONFIG_MCUBOOT_INFINITE_LOOP_AFTER_RAM_CLEANUP
                "   b       clear_end\n"
#endif /* CONFIG_MCUBOOT_INFINITE_LOOP_AFTER_RAM_CLEANUP */
#endif /* CONFIG_MCUBOOT_CLEANUP_RAM */

#ifdef CONFIG_NCS_MCUBOOT_DISABLE_SELF_RWX
                ".thumb_func\n"
                "region_disable_rwx:\n"
                "   movw r1, %6\n"
                "   movt r1, %7\n"
                "   ldr  r2, [r1]\n"
                /* Size of the region should be set at this point
                 * by NSIB's DISABLE_NEXT_W.
                 * If not, the region has not been configured yet.
                 * Set the size and address to the partition size and address.
                 */
                "   ldr r5, =%c12\n"
                "   ands r4, r2, r5\n"
                "   cbnz r4, clear_rwx\n"
                /* Set the size of the protected region */
                "   movt r2, %8\n"
                /* Set the address of the protected region */
                "   movw r5, %13\n"
                "   movt r5, %14\n"
                "   movw r6, %15\n"
                "   movt r6, %16\n"
                "   str  r6, [r5]\n"
                "   dsb\n"
                "clear_rwx:\n"
                "   bfc  r2, %9, %10\n"
                /* Disallow further modifications */
                "   orr  r2, %11\n"
                "   str  r2, [r1]\n"
                "   dsb\n"
                /* Next assembly line is important for current function */

 #endif /* CONFIG_NCS_MCUBOOT_DISABLE_SELF_RWX */

                /* Jump to reset vector of an app */
                "   bx   r0\n"
                :
                : "r" (vt->reset),
                  "r" (CONFIG_SRAM_BASE_ADDRESS),
                  "i" (CONFIG_SRAM_SIZE * 1024),
                  "r" (CLEANUP_RAM_GAP_START),
                  "r" (CLEANUP_RAM_GAP_SIZE),
                  "i" (0)
#ifdef CONFIG_NCS_MCUBOOT_DISABLE_SELF_RWX
                  , "i" (RRAMC_REGION_CONFIG_L),
                  "i" (RRAMC_REGION_CONFIG_H),
                  "i" ((PROTECTED_REGION_SIZE) / (NRF_RRAM_REGION_SIZE_UNIT)),
                  "i" (RRAMC_REGION_RWX_LSB),
                  "i" (RRAMC_REGION_RWX_WIDTH),
                  "i" (RRAMC_REGION_CONFIG_LOCK_Msk),
                  "i" (RRAMC_REGION_CONFIG_SIZE_Msk),
                  "i" (RRAMC_REGION_ADDRESS_L),
                  "i" (RRAMC_REGION_ADDRESS_H),
                  "i" (PROTECTED_REGION_START_L),
                  "i" (PROTECTED_REGION_START_H)
#endif /* CONFIG_NCS_MCUBOOT_DISABLE_SELF_RWX */
                : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "memory"
        );
}

static void do_boot(struct boot_rsp *rsp)
{
#if defined(CONFIG_NCS_MCUBOOT_MPCCONF_STATIC_WRITE_PROTECTION) && defined(MCUBOOT_DIRECT_XIP)
    nrf_mpcconf_update_active_slot(rsp);
#endif

    /* vt is static as it shall not land on the stack,
     * as this procedure modifies stack pointer before usage of *vt
     */
    static struct arm_vector_table *vt;

    /* The beginning of the image is the ARM vector table, containing
     * the initial stack pointer address and the reset vector
     * consecutively. Manually set the stack pointer and jump into the
     * reset vector
     */
#ifdef MCUBOOT_RAM_LOAD
    /* Get ram address for image */
    vt = (struct arm_vector_table *)(rsp->br_hdr->ih_load_addr + rsp->br_hdr->ih_hdr_size);
#else
    uintptr_t flash_base;
    int rc;

    /* Jump to flash image */
    rc = flash_device_base(rsp->br_flash_dev_id, &flash_base);
    assert(rc == 0);

    vt = (struct arm_vector_table *)(flash_base +
                                     rsp->br_image_off +
                                     rsp->br_hdr->ih_hdr_size);
#endif

    if (IS_ENABLED(CONFIG_SYSTEM_TIMER_HAS_DISABLE_SUPPORT)) {
        sys_clock_disable();
    }

#ifdef CONFIG_USB_DEVICE_STACK
    /* Disable the USB to prevent it from firing interrupts */
    usb_disable();
#endif
#if defined(CONFIG_BOOT_SERIAL_CDC_ACM) && defined(CONFIG_USB_DEVICE_STACK_NEXT)
	rc = boot_serial_cdc_acm_usb_next_disable();
#endif

#if defined(CONFIG_FW_INFO) && !defined(CONFIG_EXT_API_PROVIDE_EXT_API_UNUSED)
    uintptr_t fw_start_addr;

    rc = flash_device_base(rsp->br_flash_dev_id, &fw_start_addr);
    assert(rc == 0);

    fw_start_addr += rsp->br_image_off + rsp->br_hdr->ih_hdr_size;

    const struct fw_info *firmware_info = fw_info_find(fw_start_addr);
    bool provided = fw_info_ext_api_provide(firmware_info, true);

#ifdef MCUBOOT_IS_SECOND_STAGE
    /* Only fail if the immutable bootloader is present. */
    if (!provided) {
	if (firmware_info == NULL) {
            BOOT_LOG_WRN("Unable to find firmware info structure in %p", vt);
	}
        BOOT_LOG_ERR("Failed to provide EXT_APIs to %p", vt);
    }
#endif

#endif
#if CONFIG_MCUBOOT_NRF_CLEANUP_PERIPHERAL
    nrf_cleanup_peripheral();
#endif
#if defined(CONFIG_NCS_MCUBOOT_LOAD_PERIPHCONF)
    /* This can change global shared peripheral permissions so that MCUBoot no longer has access
     * to those peripherals. Therefore it must be executed after MCUBoot is finished
     * with the peripherals.
     */
    rc = nrf_load_periphconf();
    if (rc) {
        /* If a failure occurs here, it is too late to do anything reasonable with. */
        handle_late_fatal_error();
    }
#endif
#if CONFIG_MCUBOOT_CLEANUP_ARM_CORE
    cleanup_arm_interrupts(); /* Disable and acknowledge all interrupts */

#if defined(CONFIG_BOOT_DISABLE_CACHES)
    /* Flush and disable instruction/data caches before chain-loading the application */
    (void)sys_cache_instr_flush_all();
    (void)sys_cache_data_flush_all();
    sys_cache_instr_disable();
    sys_cache_data_disable();
#endif

#if CONFIG_CPU_HAS_ARM_MPU || CONFIG_CPU_HAS_NXP_SYSMPU
    z_arm_clear_arm_mpu_config();
#endif

#if defined(CONFIG_BUILTIN_STACK_GUARD) && \
    defined(CONFIG_CPU_CORTEX_M_HAS_SPLIM)
    /* Reset limit registers to avoid inflicting stack overflow on image
     * being booted.
     */
    __set_PSPLIM(0);
    __set_MSPLIM(0);
#endif

#else
    irq_lock();
#endif /* CONFIG_MCUBOOT_CLEANUP_ARM_CORE */

#ifdef CONFIG_BOOT_INTR_VEC_RELOC
#if defined(CONFIG_SW_VECTOR_RELAY)
    _vector_table_pointer = vt;
#ifdef CONFIG_CPU_CORTEX_M_HAS_VTOR
    SCB->VTOR = (uint32_t)__vector_relay_table;
#endif
#elif defined(CONFIG_CPU_CORTEX_M_HAS_VTOR)
    SCB->VTOR = (uint32_t)vt;
#endif /* CONFIG_SW_VECTOR_RELAY */
#else /* CONFIG_BOOT_INTR_VEC_RELOC */
#if defined(CONFIG_CPU_CORTEX_M_HAS_VTOR) && defined(CONFIG_SW_VECTOR_RELAY)
    _vector_table_pointer = _vector_start;
    SCB->VTOR = (uint32_t)__vector_relay_table;
#endif
#endif /* CONFIG_BOOT_INTR_VEC_RELOC */

    jump_in(vt);
}

#elif defined(CONFIG_XTENSA) || defined(CONFIG_RISCV)

#ifndef CONFIG_SOC_FAMILY_ESPRESSIF_ESP32

#define SRAM_BASE_ADDRESS	0xBE030000

static void copy_img_to_SRAM(int slot, unsigned int hdr_offset)
{
    const struct flash_area *fap;
    int area_id;
    int rc;
    unsigned char *dst = (unsigned char *)(SRAM_BASE_ADDRESS + hdr_offset);

    BOOT_LOG_INF("Copying image to SRAM");

    area_id = flash_area_id_from_image_slot(slot);
    rc = flash_area_open(area_id, &fap);
    if (rc != 0) {
        BOOT_LOG_ERR("flash_area_open failed with %d\n", rc);
        goto done;
    }

    rc = flash_area_read(fap, hdr_offset, dst, fap->fa_size - hdr_offset);
    if (rc != 0) {
        BOOT_LOG_ERR("flash_area_read failed with %d\n", rc);
        goto done;
    }

done:
    flash_area_close(fap);
}
#endif /* !CONFIG_SOC_FAMILY_ESPRESSIF_ESP32 */

/* Entry point (.ResetVector) is at the very beginning of the image.
 * Simply copy the image to a suitable location and jump there.
 */
static void do_boot(struct boot_rsp *rsp)
{
#ifndef CONFIG_SOC_FAMILY_ESPRESSIF_ESP32
    void *start;
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_ESP32 */

    BOOT_LOG_INF("br_image_off = 0x%x\n", rsp->br_image_off);
    BOOT_LOG_INF("ih_hdr_size = 0x%x\n", rsp->br_hdr->ih_hdr_size);

#ifdef CONFIG_SOC_FAMILY_ESPRESSIF_ESP32
    int slot = (rsp->br_image_off == IMAGE0_PRIMARY_START_ADDRESS) ?
                PRIMARY_SLOT : SECONDARY_SLOT;
    /* Load memory segments and start from entry point */
    start_cpu0_image(IMAGE_INDEX_0, slot, rsp->br_hdr->ih_hdr_size);
#else
    /* Copy from the flash to HP SRAM */
    copy_img_to_SRAM(0, rsp->br_hdr->ih_hdr_size);

    /* Jump to entry point */
    start = (void *)(SRAM_BASE_ADDRESS + rsp->br_hdr->ih_hdr_size);
    ((void (*)(void))start)();
#endif /* CONFIG_SOC_FAMILY_ESPRESSIF_ESP32 */
}

#elif defined(CONFIG_ARC)

/*
 * ARC vector table has a pointer to the reset function as the first entry
 * in the vector table. Assume the vector table is at the start of the image,
 * and jump to reset
 */
static void do_boot(struct boot_rsp *rsp)
{
    struct arc_vector_table {
        void (*reset)(void); /* Reset vector */
    } *vt;

#if defined(MCUBOOT_RAM_LOAD)
    vt = (struct arc_vector_table *)(rsp->br_hdr->ih_load_addr + rsp->br_hdr->ih_hdr_size);
#else
    uintptr_t flash_base;
    int rc;

    rc = flash_device_base(rsp->br_flash_dev_id, &flash_base);
    assert(rc == 0);

    vt = (struct arc_vector_table *)(flash_base + rsp->br_image_off +
                     rsp->br_hdr->ih_hdr_size);
#endif

    /* Lock interrupts and dive into the entry point */
    irq_lock();
    vt->reset();
}

#else
/* Default: Assume entry point is at the very beginning of the image. Simply
 * lock interrupts and jump there. This is the right thing to do for X86 and
 * possibly other platforms.
 */
static void do_boot(struct boot_rsp *rsp)
{
    void *start;

#if defined(MCUBOOT_RAM_LOAD)
    start = (void *)(rsp->br_hdr->ih_load_addr + rsp->br_hdr->ih_hdr_size);
#else
    uintptr_t flash_base;
    int rc;

    rc = flash_device_base(rsp->br_flash_dev_id, &flash_base);
    assert(rc == 0);

    start = (void *)(flash_base + rsp->br_image_off +
                     rsp->br_hdr->ih_hdr_size);
#endif

    /* Lock interrupts and dive into the entry point */
    irq_lock();
    ((void (*)(void))start)();
}
#endif

#if defined(CONFIG_LOG) && !defined(CONFIG_LOG_MODE_IMMEDIATE) && \
    !defined(CONFIG_LOG_PROCESS_THREAD) && !defined(CONFIG_LOG_MODE_MINIMAL)
/* The log internal thread for log processing can't transfer log well as has too
 * low priority.
 * Dedicated thread for log processing below uses highest application
 * priority. This allows to transmit all logs without adding k_sleep/k_yield
 * anywhere else int the code.
 */

/* most simple log processing theread */
void boot_log_thread_func(void *dummy1, void *dummy2, void *dummy3)
{
    (void)dummy1;
    (void)dummy2;
    (void)dummy3;

    log_init();

    while (1) {
        if (log_process() == false) {
            if (boot_log_stop) {
                break;
            }
            k_sleep(BOOT_LOG_PROCESSING_INTERVAL);
        }
    }

    k_sem_give(&boot_log_sem);
}

void zephyr_boot_log_start(void)
{
    /* start logging thread */
    k_thread_create(&boot_log_thread, boot_log_stack,
                    K_THREAD_STACK_SIZEOF(boot_log_stack),
                    boot_log_thread_func, NULL, NULL, NULL,
                    K_HIGHEST_APPLICATION_THREAD_PRIO, 0,
                    BOOT_LOG_PROCESSING_INTERVAL);

    k_thread_name_set(&boot_log_thread, "logging");
}

void zephyr_boot_log_stop(void)
{
    boot_log_stop = true;

    /* wait until log procesing thread expired
     * This can be reworked using a thread_join() API once a such will be
     * available in zephyr.
     * see https://github.com/zephyrproject-rtos/zephyr/issues/21500
     */
    (void)k_sem_take(&boot_log_sem, K_FOREVER);
}
#endif /* defined(CONFIG_LOG) && !defined(CONFIG_LOG_MODE_IMMEDIATE) && \
        * !defined(CONFIG_LOG_PROCESS_THREAD) && !defined(CONFIG_LOG_MODE_MINIMAL)
        */

#if defined(CONFIG_BOOT_SERIAL_ENTRANCE_GPIO) || defined(CONFIG_BOOT_SERIAL_PIN_RESET) \
    || defined(CONFIG_BOOT_SERIAL_BOOT_MODE) || defined(CONFIG_BOOT_SERIAL_NO_APPLICATION) \
    || defined (CONFIG_NRF_BOOT_SERIAL_BOOT_REQ)
static void boot_serial_enter()
{
    int rc;

#ifdef CONFIG_MCUBOOT_INDICATION_LED
    io_led_set(1);
#endif

    mcuboot_status_change(MCUBOOT_STATUS_SERIAL_DFU_ENTERED);

    BOOT_LOG_INF("Enter the serial recovery mode");
    rc = boot_console_init();
    __ASSERT(rc == 0, "Error initializing boot console.\n");
	boot_serial_check_start(&boot_funcs,
				CONFIG_BOOT_SERIAL_RECOVERY_TIMEOUT_MS);
#if CONFIG_BOOT_SERIAL_RECOVERY_TIMEOUT_MS > 0
	BOOT_LOG_INF("Serial recovery timed out");

#ifdef CONFIG_MCUBOOT_INDICATION_LED
	io_led_set(0);
#endif
#else
	__ASSERT(0, "Bootloader serial process was terminated unexpectedly.\n");
#endif
}
#endif

static int boot_prevalidate(void)
{
#ifdef CONFIG_NRF_MCUBOOT_BOOT_REQUEST
    uint8_t image_index;
    enum boot_slot slot;
    uint32_t area_id;
    const struct flash_area *fap;
    int rc = boot_request_init();

    if (rc != 0) {
        return rc;
    }

    for (image_index = 0; image_index < BOOT_IMAGE_NUMBER; ++image_index) {
        for (slot = BOOT_SLOT_PRIMARY; slot < BOOT_SLOT_COUNT; slot++) {
            if (boot_request_check_confirmed_slot(image_index, slot)) {
                BOOT_LOG_DBG("Confirm image: %d slot: %d due to bootloader request.",
                    image_index, slot);

                area_id = flash_area_id_from_multi_image_slot(image_index, slot);
                rc = flash_area_open(area_id, &fap);
                if (rc == 0) {
                    rc = boot_set_next(fap, true, true);
                }
            }
        }
    }
#endif
    return 0;
}

int main(void)
{
    struct boot_rsp rsp;
    int rc;
#if defined(CONFIG_BOOT_USB_DFU_GPIO) || defined(CONFIG_BOOT_USB_DFU_WAIT)
    bool usb_dfu_requested = false;
#endif
    FIH_DECLARE(fih_rc, FIH_FAILURE);

    MCUBOOT_WATCHDOG_SETUP();
    MCUBOOT_WATCHDOG_FEED();

#if !defined(MCUBOOT_DIRECT_XIP)
    BOOT_LOG_INF("Starting bootloader");
#else
    BOOT_LOG_INF("Starting Direct-XIP bootloader");
#endif

#ifdef CONFIG_MCUBOOT_INDICATION_LED
    /* LED init */
    io_led_init();
#endif

    os_heap_init();

    ZEPHYR_BOOT_LOG_START();

    (void)rc;

    mcuboot_status_change(MCUBOOT_STATUS_STARTUP);

#if defined(CONFIG_MCUBOOT_UUID_VID) || defined(CONFIG_MCUBOOT_UUID_CID)
    FIH_CALL(boot_uuid_init, fih_rc);
    if (FIH_NOT_EQ(fih_rc, FIH_SUCCESS)) {
        BOOT_LOG_ERR("Unable to initialize UUID module: %d", fih_rc);
        FIH_PANIC;
    }
#endif /* CONFIG_MCUBOOT_UUID_VID || CONFIG_MCUBOOT_UUID_CID */

    rc = boot_prevalidate();
    if (rc) {
        BOOT_LOG_ERR("Failed to prevalidate the state: %d", rc);
    }

#ifdef CONFIG_NCS_MCUBOOT_LCS_AWARE
    BOOT_LOG_INF("LCS-awareness enabled. Current LCS: %x", nrf_lcs_get());

    switch (nrf_lcs_get()) {
    case NRF_LCS_ASSEMBLY_AND_TEST:
    case NRF_LCS_PSA_ROT_PROVISIONING:
    case NRF_LCS_SECURED:
        /* Boot and update logic is allowed only in these three states. */
        break;

    default:
        BOOT_LOG_ERR("Device in an unbootable state: %x", nrf_lcs_get());
        mcuboot_status_change(MCUBOOT_STATUS_BOOT_FAILED);
        FIH_PANIC;
        return -1;
    }
#else
    BOOT_LOG_INF("LCS-awareness disabled, skipping LCS check");
#endif /* CONFIG_NCS_MCUBOOT_LCS_AWARE */

#ifdef CONFIG_BOOT_SERIAL_ENTRANCE_GPIO
    BOOT_LOG_DBG("Checking GPIO for serial recovery");
    if (io_detect_pin() &&
            !io_boot_skip_serial_recovery()) {
        boot_serial_enter();
    }
#endif

#ifdef CONFIG_BOOT_SERIAL_PIN_RESET
    BOOT_LOG_DBG("Checking RESET pin for serial recovery");
    if (io_detect_pin_reset()) {
        boot_serial_enter();
    }
#endif

#ifdef CONFIG_NRF_BOOT_SERIAL_BOOT_REQ
    if (boot_request_detect_recovery()) {
        BOOT_LOG_DBG("Staying in serial recovery");
        /* Clear the boot request to avoid infinite recovery loop */
        (void) boot_request_clear();
        boot_serial_enter();
    }
#endif

#if defined(CONFIG_BOOT_USB_DFU_GPIO)
    BOOT_LOG_DBG("Checking GPIO for USB DFU request");
    if (io_detect_pin()) {
        BOOT_LOG_DBG("Entering USB DFU");

        usb_dfu_requested = true;

#ifdef CONFIG_MCUBOOT_INDICATION_LED
        io_led_set(1);
#endif

        mcuboot_status_change(MCUBOOT_STATUS_USB_DFU_ENTERED);
    }
#elif defined(CONFIG_BOOT_USB_DFU_WAIT)
    usb_dfu_requested = true;
#endif

#if defined(CONFIG_BOOT_USB_DFU_GPIO) || defined(CONFIG_BOOT_USB_DFU_WAIT)
    if (usb_dfu_requested) {
        rc = usb_enable(NULL);
        if (rc) {
            BOOT_LOG_ERR("Cannot enable USB: %d", rc);
        } else {
            BOOT_LOG_INF("Waiting for USB DFU");

#if defined(CONFIG_BOOT_USB_DFU_WAIT)
            BOOT_LOG_DBG("Waiting for USB DFU for %dms", CONFIG_BOOT_USB_DFU_WAIT_DELAY_MS);
            mcuboot_status_change(MCUBOOT_STATUS_USB_DFU_WAITING);
            wait_for_usb_dfu(K_MSEC(CONFIG_BOOT_USB_DFU_WAIT_DELAY_MS));
            BOOT_LOG_INF("USB DFU wait time elapsed");
            mcuboot_status_change(MCUBOOT_STATUS_USB_DFU_TIMED_OUT);
#else
            wait_for_usb_dfu(K_FOREVER);
            BOOT_LOG_INF("USB DFU wait terminated");
#endif
        }
    }
#endif

#ifdef CONFIG_BOOT_SERIAL_WAIT_FOR_DFU
    /* Initialize the boot console, so we can already fill up our buffers while
     * waiting for the boot image check to finish. This image check, can take
     * some time, so it's better to reuse thistime to already receive the
     * initial mcumgr command(s) into our buffers
     */
    rc = boot_console_init();
    int timeout_in_ms = CONFIG_BOOT_SERIAL_WAIT_FOR_DFU_TIMEOUT;
    uint32_t start = k_uptime_get_32();

#ifdef CONFIG_MCUBOOT_INDICATION_LED
    io_led_set(1);
#endif
#endif

    BOOT_HOOK_GO_CALL_FIH(boot_go_hook, FIH_BOOT_HOOK_REGULAR, fih_rc, &rsp);
    if (FIH_EQ(fih_rc, FIH_BOOT_HOOK_REGULAR)) {
        FIH_CALL(boot_go, fih_rc, &rsp);
    }
    BOOT_LOG_DBG("Left boot_go with success == %d", FIH_EQ(fih_rc, FIH_SUCCESS) ? 1 : 0);

#ifdef CONFIG_NRF_MCUBOOT_BOOT_REQUEST
    (void)boot_request_clear();
#endif

#ifdef CONFIG_BOOT_SERIAL_BOOT_MODE
    if (io_detect_boot_mode()) {
        /* Boot mode to stay in bootloader, clear status and enter serial
         * recovery mode
         */
        BOOT_LOG_DBG("Staying in serial recovery");
        boot_serial_enter();
    }
#endif

#ifdef CONFIG_BOOT_SERIAL_WAIT_FOR_DFU
    timeout_in_ms -= (k_uptime_get_32() - start);
    if( timeout_in_ms <= 0 ) {
        /* at least one check if time was expired */
        timeout_in_ms = 1;
    }
    boot_serial_check_start(&boot_funcs,timeout_in_ms);

#ifdef CONFIG_MCUBOOT_INDICATION_LED
    io_led_set(0);
#endif
#endif

    if (FIH_NOT_EQ(fih_rc, FIH_SUCCESS)) {
        BOOT_LOG_ERR("Unable to find bootable image");

        mcuboot_status_change(MCUBOOT_STATUS_NO_BOOTABLE_IMAGE_FOUND);

#ifdef CONFIG_BOOT_SERIAL_NO_APPLICATION
        /* No bootable image and configuration set to remain in serial
         * recovery mode
         */
        boot_serial_enter();
#elif defined(CONFIG_BOOT_USB_DFU_NO_APPLICATION)
        rc = usb_enable(NULL);
        if (rc && rc != -EALREADY) {
            BOOT_LOG_ERR("Cannot enable USB");
        } else {
            BOOT_LOG_INF("Waiting for USB DFU");
            wait_for_usb_dfu(K_FOREVER);
        }
#endif

        FIH_PANIC;
    }

#ifdef MCUBOOT_RAM_LOAD
    BOOT_LOG_INF("Bootloader chainload address offset: 0x%x",
                 rsp.br_hdr->ih_load_addr);
#else
    BOOT_LOG_INF("Bootloader chainload address offset: 0x%x",
                 rsp.br_image_off);
#endif

    BOOT_LOG_INF("Image version: v%d.%d.%d", rsp.br_hdr->ih_ver.iv_major,
                                                    rsp.br_hdr->ih_ver.iv_minor,
                                                    rsp.br_hdr->ih_ver.iv_revision);

#if defined(MCUBOOT_DIRECT_XIP)
    BOOT_LOG_INF("Jumping to the image slot");
#else
    BOOT_LOG_INF("Jumping to the first image slot");
#endif

#if defined(CONFIG_NCS_MCUBOOT_MPC_LOCK_UICR)
    rc = mpc_lock_uicr();
    fih_rc = fih_ret_encode_zero_equality(rc);
    if (FIH_NOT_EQ(fih_rc, FIH_SUCCESS)) {
        BOOT_LOG_ERR("UICR MPC lock failed (err: %d)", rc);
        FIH_PANIC;
    }
#endif

    mcuboot_status_change(MCUBOOT_STATUS_BOOTABLE_IMAGE_FOUND);

    /* From this point MCUboot does not need access to crypto keys.
     * Clean up backend key objects and apply key access policies that
     * will take effect from now through entire boot session and application
     * run.
     */
    nrf_crypto_keys_housekeeping();

#ifdef CONFIG_FPROTECT
#ifdef CONFIG_SOC_SERIES_NRF54L
#if defined(CONFIG_SOC_NRF54L15) || defined(CONFIG_SOC_NRF54L10) || defined(CONFIG_SOC_NRF54L05)
    BUILD_ASSERT(FPROTECT_REGION_SIZE <= (62 * 1024), "Can not FPROTECT region that big");
#elif defined(CONFIG_SOC_NRF54LM20A) || defined(CONFIG_SOC_NRF54LM20B) || defined(CONFIG_SOC_NRF54LV10A) || \
   defined(CONFIG_SOC_NRF54LC10A)
    BUILD_ASSERT(FPROTECT_REGION_SIZE <= (254 * 1024), "Can not FPROTECT region that big");
#else
    #error Fprotect unsupported SOC
#endif
#endif /* CONFIG_SOC_SERIES_NRF54L */
    rc = fprotect_area(FPROTECT_REGION_OFFSET, FPROTECT_REGION_SIZE);

    if (rc != 0) {
        BOOT_LOG_ERR("Protect mcuboot flash failed, cancel startup.");
        while (1)
            ;
    }

/* Lock back PCD used for CPUNET application udapte */
#if defined(CONFIG_SOC_NRF5340_CPUAPP) && CONFIG_MCUBOOT_NETWORK_CORE_IMAGE_NUMBER != -1 && \
    defined(CONFIG_PCD_APP)
#if defined(CONFIG_BASE_BOARD_IS_NON_SECURE)
    pcd_lock_ram(false);
#else
    pcd_lock_ram(true);
#endif
#endif
#endif /* CONFIG_FPROTECT */

    ZEPHYR_BOOT_LOG_STOP();

    do_boot(&rsp);

    mcuboot_status_change(MCUBOOT_STATUS_BOOT_FAILED);

    BOOT_LOG_ERR("Never should get here");
    while (1)
        ;
}
