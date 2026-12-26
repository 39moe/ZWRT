/* SPDX-License-Identifier: GPL-2.0-only */
/* ZNP (`npu-oem`) Atomic Plugin Loader, 64-Section/64-Hook Multi-Overlay Registry,
 * Extended Trailer (SPA / RSS_MAP / Board-Gated Sections / Host Caps), Chained Sub-Hook Pinning,
 * <512B Stack Engine & FG-49 lan4 Sandbox (Pure C11)
 */
#ifndef ZNP2_LOADER_H
#define ZNP2_LOADER_H

#include "znp2_format.h"

#define ZNP2_MAX_SECTIONS_PER_PKG       64U
#define ZNP2_MAX_HOOKS_PER_PKG          64U
#define ZNP2_MAX_PATCHES_PER_PKG        64U
#define ZNP2_MAX_SPA_ENTRIES_PER_PKG    16U
#define ZNP2_MAX_ACTIVE_PKGS            4U
#define ZNP2_SANDBOX_LAN4_HW_PORT       4U

/* Hardware Abstraction Layer callbacks mapped to `zx279133_ppu_inst_block` &
 * `zx279133_ppu_instruction_read` (`BIT(12)` readback) + `usleep_range(10, 20)`
 * + SPA indirect RMW (`PORT_FLOW` & `PKT_TYPE` mem_id=64) + board runtime context.
 * All newly appended fields default cleanly to 0/NULL for legacy callers!
 */
struct znp2_hal_ops {
    void *ctx;
    int  is_zx279132;
    uint32_t active_rom_crc32;
    int (*write_cluster4)(void *ctx, uint16_t aligned_pc, const uint64_t words[4]);
    int (*read_cluster4_bit12)(void *ctx, uint16_t aligned_pc, uint64_t out_words[4]);
    void (*drain_microthreads_us)(void *ctx, uint32_t min_us, uint32_t max_us);
    int (*spa_read_addr0)(void *ctx, uint32_t hw_port, uint32_t *out_val);
    int (*spa_write_addr0)(void *ctx, uint32_t hw_port, uint32_t val);
    /* Extended ZNP Takeover HAL hooks (optional; 0/NULL preserves legacy behavior) */
    uint8_t board_hw_mask;
    uint8_t primary_hw_port;
    uint8_t rx_rss_map[2];
    uint32_t *host_caps_mask;
    int (*spa_read_ind)(void *ctx, uint32_t mem_id, uint32_t addr, uint32_t *out_val);
    int (*spa_write_ind)(void *ctx, uint32_t mem_id, uint32_t addr, uint32_t val);
    uint16_t (*remap_entry_pc_132)(void *ctx, uint16_t start_pc);
};

struct znp2_active_spa_record {
    uint32_t mem_id;
    uint32_t addr;
    uint32_t saved_val;
    uint32_t armed_val;
};

struct znp2_loaded_handle {
    int active;
    uint8_t target_chip_bit;
    uint8_t pinned_parent_mask; /* FG-82: Bitmask of parent slots (`0..3`) whose sections this pkg hooks */
    uint16_t section_count;
    uint16_t hook_count;
    uint16_t patch_count;
    uint16_t spa_count;
    uint32_t active_host_caps;
    struct znp2_section_desc sections[ZNP2_MAX_SECTIONS_PER_PKG];
    struct znp2_hook_desc hooks[ZNP2_MAX_HOOKS_PER_PKG];
    struct znp2_patch_desc patches[ZNP2_MAX_PATCHES_PER_PKG];
    struct znp2_active_spa_record spa_records[ZNP2_MAX_SPA_ENTRIES_PER_PKG];
};

/* FG-38 + FG-49 + FG-82/83: Multi-package dynamic overlay registry allowing up to 4 independent
 * `.znp2` packages (`Slot[0]` cold-boot base + `Slot[1..3]` runtime dynamic packages) to coexist
 * with cross-slot dependency pinning, runtime hook state coordination, and `lan4` sandbox isolation.
 */
struct znp2_registry {
    struct znp2_loaded_handle slots[ZNP2_MAX_ACTIVE_PKGS];
    int lan4_probe_active;
    uint16_t lan4_probe_pc;
    uint16_t lan4_probe_owner_slot;
    uint32_t lan4_saved_spa_addr0;
};

uint32_t znp2_crc32_ieee(const uint8_t *data, size_t len);

/* Standalone full-container structural + FG-33/FG-34/FG-79/FG-80/FG-82 semantic validator (< 512 B stack) */
int znp2_validate_package(const uint8_t *pkg_bytes, size_t pkg_len);

int znp2_plugin_load(const struct znp2_hal_ops *hal,
                     const uint8_t *pkg_bytes,
                     size_t pkg_len,
                     struct znp2_loaded_handle *out_handle);

int znp2_plugin_unload(const struct znp2_hal_ops *hal,
                       struct znp2_loaded_handle *handle);

void znp2_registry_init(struct znp2_registry *reg);

int znp2_registry_load(const struct znp2_hal_ops *hal,
                       struct znp2_registry *reg,
                       const uint8_t *pkg_bytes,
                       size_t pkg_len,
                       uint16_t *out_slot);

/* Load or atomically hot-replace a specific registry slot `0..3` (`Slot[0]` base, `Slot[1..3]` runtime) */
int znp2_registry_load_at_slot(const struct znp2_hal_ops *hal,
                               struct znp2_registry *reg,
                               uint16_t target_slot,
                               const uint8_t *pkg_bytes,
                               size_t pkg_len);

int znp2_registry_unload_slot(const struct znp2_hal_ops *hal,
                              struct znp2_registry *reg,
                              uint16_t slot);

int znp2_registry_unload_all(const struct znp2_hal_ops *hal,
                             struct znp2_registry *reg);

/* FG-80/83: Live resync of `eth->rx_rss_map[2]` across all active `ZNP2_PATCH_RSS_MAP_BIT27` descriptors */
int znp2_registry_resync_rss_map(const struct znp2_hal_ops *hal,
                                 const struct znp2_registry *reg,
                                 const uint8_t new_rss_map[2]);

/* FG-83: Coordinate runtime host hook mutations (`sqm_hooks_set`, `capture_mode`, `woe_mode_sync`)
 * with the ZNP hook registry so unload/reload never triggers false `-ESTALE` conflicts!
 */
int znp2_registry_query_hook_word(const struct znp2_registry *reg,
                                  uint16_t hook_pc,
                                  uint64_t *out_current_word,
                                  uint64_t *out_orig_oem_word);

int znp2_registry_sync_runtime_hook(const struct znp2_hal_ops *hal,
                                    struct znp2_registry *reg,
                                    uint16_t hook_pc,
                                    uint64_t new_word);

/* FG-49: SSH-isolated `lan4` (`hw_port == 4` ONLY!) sandbox SPA[4][0] redirect & auto-restore */
int znp2_sandbox_lan4_arm(const struct znp2_hal_ops *hal,
                          struct znp2_registry *reg,
                          uint32_t target_hw_port,
                          uint16_t slot_pc);

int znp2_sandbox_lan4_restore(const struct znp2_hal_ops *hal,
                              struct znp2_registry *reg);

#endif /* ZNP2_LOADER_H */
