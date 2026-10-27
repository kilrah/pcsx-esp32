/* Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/* Keep panic diagnostics and format strings in internal memory. */

#include "sdkconfig.h"

#if CONFIG_PCSX_P4_PANIC_RECORDS

#include <stdint.h>

#include "esp_attr.h"
#include "esp_private/panic_internal.h"
#include "esp_rom_sys.h"
#include "soc/cache_reg.h"
#include "soc/hp_system_reg.h"
#include "soc/soc.h"
#include "soc/spi_mem_c_reg.h"
#include "soc/spi_mem_s_reg.h"

void __real_esp_panic_handler(panic_info_t *info);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    esp_rom_printf(DRAM_STR("L2MEM raw=%08x st=%08x ena=%08x rec0=%08x rec1=%08x "
            "ram_ecc=%08x cache_ecc=%08x err_resp=%08x pwr=%08x subsize=%08x "
            "refresh=%08x ecc_pd=%08x\n"),
            REG_READ(HP_SYSTEM_L2_MEM_INT_RAW_REG),
            REG_READ(HP_SYSTEM_L2_MEM_INT_ST_REG),
            REG_READ(HP_SYSTEM_L2_MEM_INT_ENA_REG),
            REG_READ(HP_SYSTEM_L2_MEM_INT_RECORD0_REG),
            REG_READ(HP_SYSTEM_L2_MEM_INT_RECORD1_REG),
            REG_READ(HP_SYSTEM_L2_MEM_L2_RAM_ECC_REG),
            REG_READ(HP_SYSTEM_L2_MEM_L2_CACHE_ECC_REG),
            REG_READ(HP_SYSTEM_L2_MEM_ERR_RESP_CTRL_REG),
            REG_READ(HP_SYSTEM_L2_MEM_RAM_PWR_CTRL0_REG),
            REG_READ(HP_SYSTEM_L2_MEM_SUBSIZE_REG),
            REG_READ(HP_SYSTEM_L2_MEM_REFRESH_REG),
            REG_READ(HP_SYSTEM_ECC_PD_CTRL_REG));
    esp_rom_printf(DRAM_STR("BUS tcm_raw=%08x tcm_rec=%08x tcm_err_resp=%08x "
            "h2x_bresp=%08x err_resp_dis=%08x timeout_raw=%08x ahb_to=%08x "
            "ibus_to=%08x dbus_to=%08x\n"),
            REG_READ(HP_SYSTEM_TCM_INT_RAW_REG),
            REG_READ(HP_SYSTEM_TCM_PARITY_INT_RECORD_REG),
            REG_READ(HP_SYSTEM_TCM_ERR_RESP_CTRL_REG),
            REG_READ(HP_SYSTEM_AHB2AXI_BRESP_ERR_INT_RAW_REG),
            REG_READ(HP_SYSTEM_CORE_ERR_RESP_DIS_REG),
            REG_READ(HP_SYSTEM_CORE_TIMEOUT_INT_RAW_REG),
            REG_READ(HP_SYSTEM_CORE_AHB_TIMEOUT_REG),
            REG_READ(HP_SYSTEM_CORE_IBUS_TIMEOUT_REG),
            REG_READ(HP_SYSTEM_CORE_DBUS_TIMEOUT_REG));
    esp_rom_printf(DRAM_STR("CACHEERR l1_ctrl=%08x l1_raw=%08x l1_st=%08x l1d_id=%08x "
            "l1d_addr=%08x l2_raw=%08x l2_st=%08x l2_id=%08x l2_addr=%08x sync=%08x "
            "autoload=%08x\n"),
            REG_READ(CACHE_L1_CACHE_ACS_FAIL_CTRL_REG),
            REG_READ(CACHE_L1_CACHE_ACS_FAIL_INT_RAW_REG),
            REG_READ(CACHE_L1_CACHE_ACS_FAIL_INT_ST_REG),
            REG_READ(CACHE_L1_DCACHE_ACS_FAIL_ID_ATTR_REG),
            REG_READ(CACHE_L1_DCACHE_ACS_FAIL_ADDR_REG),
            REG_READ(CACHE_L2_CACHE_ACS_FAIL_INT_RAW_REG),
            REG_READ(CACHE_L2_CACHE_ACS_FAIL_INT_ST_REG),
            REG_READ(CACHE_L2_CACHE_ACS_FAIL_ID_ATTR_REG),
            REG_READ(CACHE_L2_CACHE_ACS_FAIL_ADDR_REG),
            REG_READ(CACHE_SYNC_CTRL_REG),
            REG_READ(CACHE_L1_DCACHE_AUTOLOAD_CTRL_REG));
    esp_rom_printf(DRAM_STR("MSPI psram raw=%08x reject=%08x axi_err=%08x ecc_err=%08x "
            "err_resp=%08x flash raw=%08x reject=%08x axi_err=%08x ecc_err=%08x "
            "err_resp=%08x\n"),
            REG_READ(SPI_MEM_S_INT_RAW_REG),
            REG_READ(SPI_MEM_S_PMS_REJECT_REG),
            REG_READ(SPI_MEM_S_AXI_ERR_ADDR_REG),
            REG_READ(SPI_MEM_S_ECC_ERR_ADDR_REG),
            REG_READ(SPI_MEM_S_AXI_ERR_RESP_EN_REG),
            REG_READ(SPI_MEM_C_INT_RAW_REG),
            REG_READ(SPI_MEM_C_PMS_REJECT_REG),
            REG_READ(SPI_MEM_C_AXI_ERR_ADDR_REG),
            REG_READ(SPI_MEM_C_ECC_ERR_ADDR_REG),
            REG_READ(SPI_MEM_C_AXI_ERR_RESP_EN_REG));
    __real_esp_panic_handler(info);
}

#endif
