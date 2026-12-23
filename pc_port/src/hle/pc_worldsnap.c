/* pc_worldsnap.c — Cross-version, cross-platform Semantic World Snapshots
 * ("IJWORLD1") for Indiana Jones and the Infernal Machine (pc_port).
 *
 * Serializes logical Sith engine state into a canonical little-endian,
 * chunked, CRC-32-verified binary file with ZERO raw guest pointers, ZERO
 * host function pointers, ZERO CPU/fiber stacks, and ZERO binary/ELF anchors.
 *
 * On load, cleanly tears down the current scene (or exits title/level-select),
 * boots the target level via scene_boot_march() (skipping startup COGs),
 * hydrates every Sith subsystem from the snapshot, and triggers PVS tile
 * streaming for the restored camera/player position.
 */
#define _GNU_SOURCE
#include "pc_worldsnap.h"

#include "types.h"
#include "f5_shared_types.h"
#include "f5_ovl_types.h"
#include "f5_ovl_ui_types.h"
#include "f5_ovl_rs3d_types.h"
#include "sith_types.h"
#include "sith_world_types.h"
#include "sith_ai_types.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#else
#include <unistd.h>
#endif

/* =========================================================================
 * External guest globals (resolved via pc_port/src/data_symbols.S)
 * ========================================================================= */

extern u32 world_ptr;
extern F5_PTR_CELL(WpCtx) wp_ctx_ptr;
extern s32 mode_cell_ptr;
extern EngineGameState g_engine_game_state;
extern u8 g_hud_saved_quick_slots[3];
extern u8 hud_config_dirty_flag;
extern s32 g_sithOverlayMap_minUnseenHintIdx;

/* SithTime & frame gates */
extern f32 gate_thresh_f;
extern f32 time_accum_f;
extern f32 frame_dt;
extern f32 sithTime_deltaMsecFloat;
extern f32 sithTime_invDeltaSeconds;
extern u32 sithTime_curFrame;
extern u32 sithPuppet_animMatrixFrameSeq;
extern u8 title_timeout_flag;
extern u32 scene_mode_progress_latch;
extern s8 sithCog_cutsceneSkipCountdown;
extern f32 rectsup_gate_f;
extern f32 progress_gate_f;
extern f32 screen_fade_rate_f;
extern f32 screen_fade_level;
extern f32 screen_fade_pos_f;
extern f32 scene_entry_timer_f;
extern f32 g_mode_progress_poll_timer;
extern f32 poll_countdown_f;

/* Inventory */
extern u32 slot_state_tbl_ptr;
extern u32 slot_desc_res_ptr;

/* Player / Weapon / Whip / Controls / Vehicles */
extern u32 actor_rec_ptr_arr[24];
extern F5_PTR_CELL(F5_PTR_CELL(u32)) cur_actor_ptr;
extern u8 sithPlayer_numPlayers;
extern u8 sithPlayer_curActorSlotIdx;
extern u8 sithPlayer_bDyingResetPending;
extern f32 dt_accum_f;
extern s32 sithPlayer_pendingActionState;
extern f32 float_ramp_f;
extern s8 sithPlayer_bSplashBubblePending;

extern s32 obj_state171_w;
extern f32 actor_deadline_a_f;
extern f32 actor_deadline_b_f;
extern u8 weapon_update_input_gate_flag;
extern u8 weapon_aim_input_gate_flag;
extern u8 held_weapon_input_gate_flag_a;
extern s8 sithWeapon_playerWhipHolsterSwapRefNum;
extern s8 sithWeapon_playerPistolHolsterSwapRefNum;
extern s8 sithWeapon_playerBackHolsterSwapRefNum;

extern u32 whip_target_thing_ptr;
extern u32 sithWhip_pSwingTargetThing;
extern u32 sithWhip_pClimbTargetThing;
extern s32 whip_climb_mode_flags;
extern f32 jump_height_ref_f;
extern u8 whip_climb_finished_flag;
extern u8 sith_whip_search_whip_flag;

extern u32 jewel_fly_target_thing_ptr;
extern u32 g_sithPlayerControls_pBoardedVehicleThing;
extern u32 claimed_actor_pp;
extern u32 actor_probe_result_w;
extern u32 sithPlayerControls_pStickyTargetThing;
extern u32 target_sticky_lock_pp;
extern u32 sithPlayerActions_pCurClimbSurface;
extern u32 sithPlayerActions_pCurCollidedSurface;
extern u32 g_sithPlayer_climbHitSector;
extern u32 g_sithPlayerControls_pPushPullPuppetTrack;
extern u8 sithPlayerActions_bJewelFlying;
extern s32 sithPlayerActions_jewelFlyPuppetTrack;
extern s32 slot_scale_stage_cell;
extern u32 sithPlayerActions_msecLastActivateTime;
extern s32 sithPlayerActions_climbProbeFlags;
extern F5Vec3f sithPlayerActions_vecClimbWallNormal;
extern f32 sithPlayerActions_climbLedgeDist;
extern s32 puppet_climb_move_code;
extern u8 sithPlayerControls_bClimbHandToggle;
extern u8 g_sithPlayerControls_bPullingObject;
extern f32 actor_flt_timer_f;
extern f32 actor_button_state_timer_seconds;
extern u8 sith_player_controls_puppet_ptr_value;
extern u32 g_sithPlayerControls_climbProbeState;
extern u8 sithPlayerControls_bActorClaimed;

extern HangState sithVehicleControls_raftPaddleState;
extern f32 sithVehicleControls_secRaftRowStartTime;
extern MoveCtrl sithVehicleControls_mineCarMoveCtrl;
extern s32 sithVehicleControls_bMineCarMoving;
extern u8 jeep_move_state_byte_a;
extern u8 jeep_move_state_byte_b;
extern u8 sithVehicleControls_bJeepDismountBlocked;
extern u8 sithVehicleControls_bRaftExitBlocked;
extern s32 sithVehicleControls_paddleSide;
extern u8 g_sithVehicleControls_raftRowingActive;

/* AI / Awareness / Waypoints */
extern u32 sithAI_apControlBlocks[150];
extern s16 sithAI_lastUsedAIIndex;
extern u8 sith_ai_table[150];
extern u16 rs3d_byte_counter_h;
extern f32 sithAIAwareness_numEvents;
extern SithLoKeyRecord key_record_table_cell[32];
extern SithLoWpNode ai_waypoint_node_table_60[60];
extern SithWpTurnCacheEntry sithAIUtil_aWpntOwners[10];
extern u32 sithAIUtil_activeWpntLayer;

/* SithAnimate */
extern SithActiveAnimEntry sithAnimate_aAnims[48];
extern s16 sith_animate_table[48];
extern s16 anim_next_slot_index;
extern s16 walk_prev_idx_s;
extern u16 anim_next_id_counter;
extern u32 g_sithAnimate_pActivePushPullAnim;

/* SithCamera */
extern SithCameraCtrlSlot camera_control_slot_table[8];
extern u32 player_ctrl_ptr;
extern SithLogoOrientBasis sithCamera_camInfo;
extern u8 sithCamera_bCutsceneCamActive;
extern u8 sithCamera_bCutsceneDisabled;
extern u8 sithCamera_bLetterboxActive;
extern u8 g_sithCamera_bUseRigCamera;
extern u32 sithCamera_pFollowAnchorSector;
extern F5Vec3f sithCamera_vecExtCameraOffset;
extern F5Vec3f sithCamera_vecExtCameraLookOffset;
extern F5Vec3f sithCamera_vecExtCameraPrevLookOffset;
extern F5Vec3f sithCamera_vecFollowAnchor;
extern F5Vec3f sithCamera_vecSmoothFocusPos;
extern F5Vec3f camera_cinematic_path_points_first[16];
extern s32 sithCamera_numPathPoints;
extern u8 sithCamera_bUnderwater;
extern u8 sithCamera_bTargetLockActive;
extern u8 sithCamera_bTargetLockMode;
extern s32 sithCamera_followOffsetMode;
extern f32 sithCamera_focusFadeAlpha;
extern f32 g_sithCamera_focusZoomScale;
extern f32 sithCamera_crawlStartDist;
extern f32 sithCamera_recenterDelayTimer;
extern u8 sithCamera_bRecenterPending;

/* COG & Timers & Sound */
#ifdef __DREAMCAST__
#include "dc_save.h"
#include "pc_guestmem.h"
#define WS_COG_GLOBAL_REGS ((f32 *)pc_guest_ptr(0x4004A4C0u))
#define WS_COG_ZERO_VEC_VA ((u32)pc_guest_ptr(0x4004A510u))
#else
#define WS_COG_GLOBAL_REGS ((f32 *)(uintptr_t)0x4004A4C0u)
#define WS_COG_ZERO_VEC_VA 0x4004A510u
#endif
extern u32 g_sithCog_pUiControlCog;
extern u8 cog_level_reset_gate_flag;
extern s8 cog_last_dispatched_msg_type;
extern f32 mode_adv_timer_f;
extern TimerTblEntry delayed_timer_callback_entries[5];
extern F5Ptr32 sithEvent_pFirstQueuedEvent;
extern TimerRecord g_delayed_timer_record_pool[64];
extern u8 delayed_record_free_stack_indexes[65];
extern u8 g_delayed_timer_free_top;
extern AudioChanSlot sithSound_aChannelSlots[64];
extern u32 sithSound_pCurSectorMusicDesc;
extern s32 sithSound_curSectorMusicChannel;

/* Matched engine helpers */
extern void *heap_alloc(u32 size, u16 align);
extern void heap_free(void *ptr);
extern void mem_zero_dcache(void *ptr, s32 len);
extern void sithThing_FreeThing(s32 thingValue);
extern void sithThing_InitializeWorldThings(void);
extern void sithPlayerControls_AddAutoAimTarget(void *actorPtr);
extern void sithPlayerControls_RemoveAutoAimTarget(s32 actorPtr);
extern void sithAI_ResetAllAIs(void);
extern void sithAnimate_FreeAllAnims(void);
extern void delayed_timer_free_stack_reset(void);
extern TimerRecord *alloc_delayed_record_from_pool(void);
extern void insert_record_sorted_by_key_into_head_list(TimerRecord *rec);
extern void sub88_child_block_alloc_link(s32 owner_rec);
extern void aux88_attach_table_lazy_alloc(u32 *aux_base);
extern void aux88_kind1_record_rand_init(void *aux, u32 model_ptr);
extern void obj_group_nodes_init(void *thing);
extern s32 sithThing_AddSwapEntry(SithThing *pThing, s32 meshNum, void *pSrcModel, s32 meshNumSrc);
extern void paged_file_cache_load(void *cache, void *item);
extern void anim_task_register(void *animNodePtr, void *taskHolderPtr, f32 delayFloat, s32 taskFlagsWord);
extern void *tex_inst_rec_ptr_by_entry_get(u16 idx);
extern void sithThing_RefreshSlotBitmapState(void *surfPtr);
extern void sector_tiles_load_new(s32 dynTaskCtx);
extern void inv_menu_close(void *scene_ctx, void *boot_ctx_buf);
extern void sithSoundMixer_FadeVolume(s32 chanIdWord, f32 targetValFloat, f32 deltaTimeFloat);
extern void sithParticle_Initalize(SithThing *pThing);
extern void sithWeapon_InitalizeActor(SithThing *pThing);
extern s16 sithInventory_GetInventory(s32 slot_idx);
extern s32 sithInventory_IsInventoryAvailable(s32 slot_idx);
extern s32 hud_quick_slot_assign(void *obj, s32 idx, u32 key, u8 *found_ptr, u8 do_commit);
extern u32 hud_slot_item_get(void *obj, s32 idx);
extern void hud_quick_slot_dim_by_item(void *obj, s32 item_id);

/* Puppet done_callback functions (stable enum IDs 1..7) */
extern void sithPuppet_DefaultCallback(void);
extern void sithPuppet_PlayIdleMode(void);
extern void sithPlayerControls_PuppetCallback(void);
extern void sithVehicleControls_PuppetCallback(void);
extern void sithAIMove_PuppetCallback(void);
extern void sithWhip_WhipClimbPuppetCallback(void);
extern void sithWhip_ClimbDismountPuppetCallback(void);

/* =========================================================================
 * CRC-32 and atomic file I/O (pc_worldsnap_level_name & peek_header live in
 * pc_savestate.c inside pc_substrate for clean link ordering on ELF + PE)
 * ========================================================================= */

static uint32_t ws_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static void ws_ensure_parent_dir(const char *path)
{
    char buf[1024];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(buf))
        return;
    memcpy(buf, path, len + 1);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
#ifdef _WIN32
            if (p == buf + 2 && buf[1] == ':')
                continue;
#endif
            char sep = *p;
            *p = 0;
#ifdef _WIN32
            _mkdir(buf);
#else
            mkdir(buf, 0777);
#endif
            *p = sep;
        }
    }
}

static int ws_atomic_write(const char *path, const uint8_t *data, size_t len)
{
#ifdef __DREAMCAST__
    return dc_quicksave_store(data, len); /* dc_port: a la VMU, en segundo plano */
#else
    char tmp[1088];
    if (strlen(path) + 5 >= sizeof(tmp))
        return -1;
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    ws_ensure_parent_dir(path);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return -1;
    if (fwrite(data, 1, len, f) != len || fflush(f) != 0) {
        fclose(f);
        remove(tmp);
        return -1;
    }
    if (fclose(f) != 0) {
        remove(tmp);
        return -1;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
        remove(tmp);
        return -1;
    }
#else
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
#endif
    return 0;
#endif
}

/* =========================================================================
 * Growable little-endian byte writer & bounds-checked reader
 * ========================================================================= */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    int      err;
} ws_buf_t;

static void wb_init(ws_buf_t *b)
{
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->err = 0;
}

static void wb_free(ws_buf_t *b)
{
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static int wb_reserve(ws_buf_t *b, size_t extra)
{
    if (b->err) return 0;
    if (b->len + extra <= b->cap) return 1;
#ifdef __DREAMCAST__ /* quedan unos 400 KB: crece justo, no al doble */
    size_t ncap = b->cap ? b->cap + 24576 : 155648;
    while (ncap < b->len + extra) ncap += 24576;
#else
    size_t ncap = b->cap ? b->cap * 2 : 65536;
    while (ncap < b->len + extra) ncap *= 2;
#endif
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) { b->err = 1; return 0; }
    b->data = nd;
    b->cap = ncap;
    return 1;
}

static void wb_bytes(ws_buf_t *b, const void *src, size_t n)
{
    if (n == 0 || !wb_reserve(b, n)) return;
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void wb_u8(ws_buf_t *b, uint8_t v)   { wb_bytes(b, &v, 1); }
static void wb_s8(ws_buf_t *b, int8_t v)    { wb_bytes(b, &v, 1); }
static void wb_u16(ws_buf_t *b, uint16_t v) { wb_bytes(b, &v, 2); }
static void wb_s16(ws_buf_t *b, int16_t v)  { wb_bytes(b, &v, 2); }
static void wb_u32(ws_buf_t *b, uint32_t v) { wb_bytes(b, &v, 4); }
static void wb_s32(ws_buf_t *b, int32_t v)  { wb_bytes(b, &v, 4); }
static void wb_f32(ws_buf_t *b, float v)    { wb_bytes(b, &v, 4); }

static size_t wb_begin_chunk(ws_buf_t *b, const char tag[4], uint32_t ver)
{
    wb_bytes(b, tag, 4);
    wb_u32(b, ver);
    size_t len_off = b->len;
    wb_u32(b, 0u);
    return len_off;
}

static void wb_end_chunk(ws_buf_t *b, size_t len_off)
{
    if (b->err) return;
    uint32_t chunk_len = (uint32_t)(b->len - (len_off + 4));
    memcpy(b->data + len_off, &chunk_len, 4);
}

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
    int            err;
} ws_rd_t;

static void wr_init(ws_rd_t *r, const uint8_t *data, size_t len)
{
    r->data = data;
    r->len = len;
    r->pos = 0;
    r->err = 0;
}

static int wr_bytes(ws_rd_t *r, void *dst, size_t n)
{
    if (r->err || r->pos + n > r->len) { r->err = 1; return 0; }
    if (n > 0) memcpy(dst, r->data + r->pos, n);
    r->pos += n;
    return 1;
}

static uint8_t  wr_u8(ws_rd_t *r)  { uint8_t v = 0;  wr_bytes(r, &v, 1); return v; }
static int8_t   wr_s8(ws_rd_t *r)  { int8_t v = 0;   wr_bytes(r, &v, 1); return v; }
static uint16_t wr_u16(ws_rd_t *r) { uint16_t v = 0; wr_bytes(r, &v, 2); return v; }
static int16_t  wr_s16(ws_rd_t *r) { int16_t v = 0;  wr_bytes(r, &v, 2); return v; }
static uint32_t wr_u32(ws_rd_t *r) { uint32_t v = 0; wr_bytes(r, &v, 4); return v; }
static int32_t  wr_s32(ws_rd_t *r) { int32_t v = 0;  wr_bytes(r, &v, 4); return v; }
static float    wr_f32(ws_rd_t *r) { float v = 0.0f; wr_bytes(r, &v, 4); return v; }

/* =========================================================================
 * Semantic Guest-Pointer <-> Stable-ID Converters
 * ========================================================================= */

static int32_t ptr_to_thing_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->things) return -1;
    if (p < w->things) return -1;
    u32 diff = p - w->things;
    if ((diff % sizeof(SithThing)) != 0) return -1;
    u32 idx = diff / sizeof(SithThing);
    return (idx < w->thing_count) ? (int32_t)idx : -1;
}

static u32 thing_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->things || (u32)idx >= w->thing_count) return 0;
    return w->things + (u32)idx * (u32)sizeof(SithThing);
}

static int32_t ptr_to_sector_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->cells || p < w->cells) return -1;
    u32 diff = p - w->cells;
    if ((diff & 0x3Fu) != 0) return -1;
    u32 idx = diff >> 6;
    return (idx < w->cell_count) ? (int32_t)idx : -1;
}

static u32 sector_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->cells || (u32)idx >= w->cell_count) return 0;
    return w->cells + ((u32)idx << 6);
}

static int32_t ptr_to_surface_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->head_base || p < w->head_base) return -1;
    u32 diff = p - w->head_base;
    if ((diff & 7u) != 0) return -1;
    u32 idx = diff >> 3;
    return (idx < w->count_u16) ? (int32_t)idx : -1;
}

static u32 surface_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->head_base || (u32)idx >= w->count_u16) return 0;
    return w->head_base + ((u32)idx << 3);
}

static int32_t ptr_to_cog_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->cog_nodes || !w->cog_offsets) return -1;
    const u16 *offs = (const u16 *)(uintptr_t)w->cog_offsets;
    for (u32 i = 0; i < w->cog_count; i++) {
        if (w->cog_nodes + (u32)offs[i] == p)
            return (int32_t)i;
    }
    return -1;
}

static u32 cog_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->cog_nodes || !w->cog_offsets || (u32)idx >= w->cog_count) return 0;
    const u16 *offs = (const u16 *)(uintptr_t)w->cog_offsets;
    return w->cog_nodes + (u32)offs[idx];
}

static int32_t ptr_to_ktrk_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->puppet_tracks || p < w->puppet_tracks) return -1;
    u32 diff = p - w->puppet_tracks;
    if ((diff % 0x38u) != 0) return -1;
    u32 idx = diff / 0x38u;
    return (idx < w->wrld_count_1a) ? (int32_t)idx : -1;
}

static u32 ktrk_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->puppet_tracks || (u32)idx >= w->wrld_count_1a) return 0;
    return w->puppet_tracks + (u32)idx * 0x38u;
}

static int32_t ptr_to_model_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->mesh_mgr) return -1;
    WorldMeshMgr *mgr = (WorldMeshMgr *)(uintptr_t)w->mesh_mgr;
    if (!mgr->base || !mgr->indices) return -1;
    const u16 *idxs = (const u16 *)(uintptr_t)mgr->indices;
    for (u32 i = 0; i < w->mesh_idx_count; i++) {
        if (mgr->base + (u32)idxs[i] == p)
            return (int32_t)i;
    }
    return -1;
}

static u32 model_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->mesh_mgr || (u32)idx >= w->mesh_idx_count) return 0;
    WorldMeshMgr *mgr = (WorldMeshMgr *)(uintptr_t)w->mesh_mgr;
    if (!mgr->base || !mgr->indices) return 0;
    const u16 *idxs = (const u16 *)(uintptr_t)mgr->indices;
    return mgr->base + (u32)idxs[idx];
}

static int32_t ptr_to_sprite_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->rec1c_base || p < w->rec1c_base) return -1;
    u32 diff = p - w->rec1c_base;
    if ((diff % 0x1Cu) != 0) return -1;
    u32 idx = diff / 0x1Cu;
    return (idx < w->sprite_count) ? (int32_t)idx : -1;
}

static u32 sprite_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->rec1c_base || (u32)idx >= w->sprite_count) return 0;
    return w->rec1c_base + (u32)idx * 0x1Cu;
}

static int32_t ptr_to_aiclass_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->subd30_recs || p < w->subd30_recs) return -1;
    u32 diff = p - w->subd30_recs;
    if ((diff % 0xD30u) != 0) return -1;
    u32 idx = diff / 0xD30u;
    return (idx < w->subd30_count) ? (int32_t)idx : -1;
}

static u32 aiclass_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->subd30_recs || (u32)idx >= w->subd30_count) return 0;
    return w->subd30_recs + (u32)idx * 0xD30u;
}

static int32_t ptr_to_animtable_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->sub23_recs || p < w->sub23_recs) return -1;
    u32 diff = p - w->sub23_recs;
    if ((diff % 0x23u) != 0) return -1;
    u32 idx = diff / 0x23u;
    return (idx < w->sub23_count) ? (int32_t)idx : -1;
}

static u32 animtable_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->sub23_recs || (u32)idx >= w->sub23_count) return 0;
    return w->sub23_recs + (u32)idx * 0x23u;
}

static int32_t ptr_to_soundclass_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->sub11c_recs || p < w->sub11c_recs) return -1;
    u32 diff = p - w->sub11c_recs;
    if ((diff % 0x11Cu) != 0) return -1;
    u32 idx = diff / 0x11Cu;
    return (idx < w->sub11c_count) ? (int32_t)idx : -1;
}

static u32 soundclass_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->sub11c_recs || (u32)idx >= w->sub11c_count) return 0;
    return w->sub11c_recs + (u32)idx * 0x11Cu;
}

static int32_t ptr_to_path_rec_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->path_recs || p < w->path_recs) return -1;
    u32 diff = p - w->path_recs;
    if ((diff % 0x18u) != 0) return -1;
    return (int32_t)(diff / 0x18u);
}

static u32 path_rec_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->path_recs) return 0;
    return w->path_recs + (u32)idx * 0x18u;
}

static int32_t ptr_to_aiframe_idx(u32 p)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->flags_s32 || p < w->flags_s32) return -1;
    u32 diff = p - w->flags_s32;
    if ((diff % 0x0Cu) != 0) return -1;
    u32 idx = diff / 0x0Cu;
    return (idx < w->aimf_count) ? (int32_t)idx : -1;
}

static u32 aiframe_idx_to_ptr(int32_t idx)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (idx < 0 || !w || !w->flags_s32 || (u32)idx >= w->aimf_count) return 0;
    return w->flags_s32 + (u32)idx * 0x0Cu;
}

static int32_t ptr_to_cam_slot_idx(u32 p)
{
    u32 base = (u32)(uintptr_t)&camera_control_slot_table[0];
    if (!p || p < base) return -1;
    u32 diff = p - base;
    if ((diff % (u32)sizeof(SithCameraCtrlSlot)) != 0) return -1;
    u32 idx = diff / (u32)sizeof(SithCameraCtrlSlot);
    return (idx < 8u) ? (int32_t)idx : -1;
}

static u32 cam_slot_idx_to_ptr(int32_t idx)
{
    if (idx < 0 || idx >= 8) return 0;
    return (u32)(uintptr_t)&camera_control_slot_table[idx];
}

static int32_t ptr_to_anim_slot_idx(u32 p)
{
    u32 base = (u32)(uintptr_t)&sithAnimate_aAnims[0];
    if (!p || p < base) return -1;
    u32 diff = p - base;
    if ((diff % (u32)sizeof(SithActiveAnimEntry)) != 0) return -1;
    u32 idx = diff / (u32)sizeof(SithActiveAnimEntry);
    return (idx < 48u) ? (int32_t)idx : -1;
}

static u32 anim_slot_idx_to_ptr(int32_t idx)
{
    if (idx < 0 || idx >= 48) return 0;
    return (u32)(uintptr_t)&sithAnimate_aAnims[idx];
}

static void ptr_to_puppet_track_id(u32 p, int32_t *out_thing_idx, int8_t *out_track_idx)
{
    *out_thing_idx = -1;
    *out_track_idx = -1;
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (!p || !w || !w->things) return;
    SithThing *things = (SithThing *)(uintptr_t)w->things;
    for (u32 i = 0; i < w->thing_count; i++) {
        if (things[i].type == 0 || things[i].puppetEntriesU.puppetEntries == 0)
            continue;
        u32 pup = things[i].puppetEntriesU.puppetEntries;
        u32 tr0 = pup + (u32)offsetof(RdPuppet, tracks[0]);
        if (p >= tr0 && p < tr0 + 4u * (u32)sizeof(RdPuppetTrack)) {
            u32 diff = p - tr0;
            if ((diff % (u32)sizeof(RdPuppetTrack)) == 0) {
                *out_thing_idx = (int32_t)i;
                *out_track_idx = (int8_t)(diff / (u32)sizeof(RdPuppetTrack));
                return;
            }
        }
    }
}

static u32 puppet_track_id_to_ptr(int32_t thing_idx, int8_t track_idx)
{
    if (thing_idx < 0 || track_idx < 0 || track_idx >= 4) return 0;
    u32 tp = thing_idx_to_ptr(thing_idx);
    if (!tp) return 0;
    SithThing *t = (SithThing *)(uintptr_t)tp;
    if (!t->puppetEntriesU.puppetEntries) return 0;
    return t->puppetEntriesU.puppetEntries
         + (u32)offsetof(RdPuppet, tracks[0])
         + (u32)track_idx * (u32)sizeof(RdPuppetTrack);
}

/* Stable enum IDs for RdPuppetTrack::done_callback */
static uint8_t puppet_cb_to_enum(u32 fn_va)
{
    if (fn_va == 0) return 0;
    if (fn_va == (u32)(uintptr_t)&sithPuppet_DefaultCallback)          return 1;
    if (fn_va == (u32)(uintptr_t)&sithPuppet_PlayIdleMode)             return 2;
    if (fn_va == (u32)(uintptr_t)&sithPlayerControls_PuppetCallback)   return 3;
    if (fn_va == (u32)(uintptr_t)&sithVehicleControls_PuppetCallback)  return 4;
    if (fn_va == (u32)(uintptr_t)&sithAIMove_PuppetCallback)           return 5;
    if (fn_va == (u32)(uintptr_t)&sithWhip_WhipClimbPuppetCallback)    return 6;
    if (fn_va == (u32)(uintptr_t)&sithWhip_ClimbDismountPuppetCallback) return 7;
    fprintf(stderr, "[pc_worldsnap] WARN: unknown puppet done_callback 0x%08x\n", fn_va);
    return 0;
}

static u32 puppet_enum_to_cb(uint8_t id)
{
    switch (id) {
        case 1: return (u32)(uintptr_t)&sithPuppet_DefaultCallback;
        case 2: return (u32)(uintptr_t)&sithPuppet_PlayIdleMode;
        case 3: return (u32)(uintptr_t)&sithPlayerControls_PuppetCallback;
        case 4: return (u32)(uintptr_t)&sithVehicleControls_PuppetCallback;
        case 5: return (u32)(uintptr_t)&sithAIMove_PuppetCallback;
        case 6: return (u32)(uintptr_t)&sithWhip_WhipClimbPuppetCallback;
        case 7: return (u32)(uintptr_t)&sithWhip_ClimbDismountPuppetCallback;
        default: return 0;
    }
}

/* =========================================================================
 * Helper: determine pUserBlock kind/size for a SithThing
 * ========================================================================= */
#define WS_UB_NONE    0u
#define WS_UB_JEEP    1u /* 0x17C B */
#define WS_UB_MINECAR 2u /* 0x9C B  */
#define WS_UB_QUETZ   3u /* 0x85C B */
#define WS_UB_SWIM    4u /* 0x0C B  */

static uint8_t thing_userblock_kind(const SithThing *t, u32 *out_sz)
{
    *out_sz = 0;
    if (!t->pUserBlock) return WS_UB_NONE;
    if (t->type == SITH_THING_PLAYER) {
        *out_sz = 0x0Cu;
        return WS_UB_SWIM;
    }
    if (t->state_5 == 1) {
        if (t->flags3U.flags3 & 0x04000000u) {
            *out_sz = 0x17Cu;
            return WS_UB_JEEP;
        }
        if (t->flags3U.flags3 & 0x01000000u) {
            *out_sz = 0x9Cu;
            return WS_UB_MINECAR;
        }
    }
    /* Quetzalcoatl tail/strike chain block (0x85C B) */
    if (t->type == SITH_THING_ACTOR) {
        *out_sz = 0x85Cu;
        return WS_UB_QUETZ;
    }
    return WS_UB_NONE;
}

/* Thing sub-block presence bitmask */
#define WS_TSUB_JOINTS   (1u << 0)
#define WS_TSUB_PUPPET   (1u << 1)
#define WS_TSUB_USERBLK  (1u << 2)
#define WS_TSUB_SWAPS    (1u << 3)
#define WS_TSUB_DYNPATH  (1u << 4)

/* =========================================================================
 * Chunk Writers
 * ========================================================================= */

static void write_chunk_TIME(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "TIME", 1u);
    wb_f32(b, gate_thresh_f);
    wb_f32(b, time_accum_f);
    wb_f32(b, frame_dt);
    wb_f32(b, sithTime_deltaMsecFloat);
    wb_f32(b, sithTime_invDeltaSeconds);
    wb_u32(b, sithTime_curFrame);
    wb_u32(b, sithPuppet_animMatrixFrameSeq);
    wb_end_chunk(b, c);
}

static void write_chunk_GSTA(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "GSTA", 1u);
    /* Sync live HUD C-button quick slots into g_hud_saved_quick_slots before saving */
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    if (w && w->sprite_tex) {
        void *hud = (void *)(uintptr_t)w->sprite_tex;
        for (int i = 0; i < 3; i++) {
            g_hud_saved_quick_slots[i] = (u8)hud_slot_item_get(hud, i + 2);
        }
    }
    wb_bytes(b, &g_engine_game_state, sizeof(EngineGameState));
    wb_bytes(b, g_hud_saved_quick_slots, 3);
    wb_u8(b, hud_config_dirty_flag);
    wb_s32(b, g_sithOverlayMap_minUnseenHintIdx);
    wb_end_chunk(b, c);
}

static void write_chunk_INVT(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "INVT", 1u);
    uint8_t has_tbl = (slot_state_tbl_ptr != 0) ? 1u : 0u;
    wb_u8(b, has_tbl);
    if (has_tbl) {
        wb_bytes(b, (const void *)(uintptr_t)slot_state_tbl_ptr, sizeof(SithInventorySlotTable));
    }
    uint8_t has_desc = (slot_desc_res_ptr != 0) ? 1u : 0u;
    wb_u8(b, has_desc);
    if (has_desc) {
        const u8 *base = (const u8 *)(uintptr_t)slot_desc_res_ptr;
        for (int i = 0; i < 128; i++) {
            u16 flg = 0;
            memcpy(&flg, base + i * 0x10, 2);
            wb_u16(b, flg);
        }
    }
    wb_end_chunk(b, c);
}

static void write_chunk_PLAY(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "PLAY", 1u);
    /* Player registry */
    for (int i = 0; i < 24; i++)
        wb_s32(b, ptr_to_thing_idx(actor_rec_ptr_arr[i]));
    wb_u8(b, sithPlayer_numPlayers);
    wb_u8(b, sithPlayer_curActorSlotIdx);
    wb_u8(b, sithPlayer_bDyingResetPending);
    wb_s8(b, sithPlayer_bSplashBubblePending);
    wb_f32(b, dt_accum_f);
    wb_s32(b, sithPlayer_pendingActionState);
    wb_f32(b, float_ramp_f);

    /* Weapon */
    wb_s32(b, obj_state171_w);
    wb_f32(b, actor_deadline_a_f);
    wb_f32(b, actor_deadline_b_f);
    wb_u8(b, weapon_update_input_gate_flag);
    wb_u8(b, weapon_aim_input_gate_flag);
    wb_u8(b, held_weapon_input_gate_flag_a);
    wb_s8(b, sithWeapon_playerWhipHolsterSwapRefNum);
    wb_s8(b, sithWeapon_playerPistolHolsterSwapRefNum);
    wb_s8(b, sithWeapon_playerBackHolsterSwapRefNum);

    /* Whip */
    wb_s32(b, ptr_to_thing_idx(whip_target_thing_ptr));
    wb_s32(b, ptr_to_thing_idx(sithWhip_pSwingTargetThing));
    wb_s32(b, ptr_to_thing_idx(sithWhip_pClimbTargetThing));
    wb_s32(b, whip_climb_mode_flags);
    wb_f32(b, jump_height_ref_f);
    wb_u8(b, whip_climb_finished_flag);
    wb_u8(b, sith_whip_search_whip_flag);

    /* PlayerControls & Actions */
    wb_s32(b, ptr_to_thing_idx(jewel_fly_target_thing_ptr));
    wb_s32(b, ptr_to_thing_idx(g_sithPlayerControls_pBoardedVehicleThing));
    wb_s32(b, ptr_to_thing_idx(claimed_actor_pp));
    wb_s32(b, ptr_to_thing_idx(actor_probe_result_w));
    wb_s32(b, ptr_to_thing_idx(sithPlayerControls_pStickyTargetThing));
    wb_s32(b, ptr_to_thing_idx(target_sticky_lock_pp));
    wb_s32(b, ptr_to_surface_idx(sithPlayerActions_pCurClimbSurface));
    wb_s32(b, ptr_to_surface_idx(sithPlayerActions_pCurCollidedSurface));
    wb_s32(b, ptr_to_sector_idx(g_sithPlayer_climbHitSector));
    {
        int32_t pt_thing = -1;
        int8_t pt_track = -1;
        ptr_to_puppet_track_id(g_sithPlayerControls_pPushPullPuppetTrack, &pt_thing, &pt_track);
        wb_s32(b, pt_thing);
        wb_s8(b, pt_track);
    }
    wb_u8(b, sithPlayerActions_bJewelFlying);
    wb_s32(b, sithPlayerActions_jewelFlyPuppetTrack);
    wb_s32(b, slot_scale_stage_cell);
    wb_u32(b, sithPlayerActions_msecLastActivateTime);
    wb_s32(b, sithPlayerActions_climbProbeFlags);
    wb_bytes(b, &sithPlayerActions_vecClimbWallNormal, sizeof(F5Vec3f));
    wb_f32(b, sithPlayerActions_climbLedgeDist);
    wb_s32(b, puppet_climb_move_code);
    wb_u8(b, sithPlayerControls_bClimbHandToggle);
    wb_u8(b, g_sithPlayerControls_bPullingObject);
    wb_f32(b, actor_flt_timer_f);
    wb_f32(b, actor_button_state_timer_seconds);
    wb_u8(b, sith_player_controls_puppet_ptr_value);
    wb_u32(b, g_sithPlayerControls_climbProbeState);
    wb_u8(b, sithPlayerControls_bActorClaimed);

    /* VehicleControls */
    wb_bytes(b, &sithVehicleControls_raftPaddleState, sizeof(HangState));
    wb_f32(b, sithVehicleControls_secRaftRowStartTime);
    wb_bytes(b, &sithVehicleControls_mineCarMoveCtrl, sizeof(MoveCtrl));
    wb_s32(b, sithVehicleControls_bMineCarMoving);
    wb_u8(b, jeep_move_state_byte_a);
    wb_u8(b, jeep_move_state_byte_b);
    wb_u8(b, sithVehicleControls_bJeepDismountBlocked);
    wb_u8(b, sithVehicleControls_bRaftExitBlocked);
    wb_s32(b, sithVehicleControls_paddleSide);
    wb_u8(b, g_sithVehicleControls_raftRowingActive);
    wb_end_chunk(b, c);
}

static void write_chunk_WRLD(ws_buf_t *b)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    WpCtx *wp = F5_PTR_GET(wp_ctx_ptr, WpCtx);
    size_t c = wb_begin_chunk(b, "WRLD", 1u);

    /* 1. Sectors mutable fields */
    wb_u16(b, w->cell_count);
    const SithSectorRec *secs = (const SithSectorRec *)(uintptr_t)w->cells;
    for (u32 i = 0; i < w->cell_count; i++) {
        const u8 *raw = (const u8 *)&secs[i];
        wb_u16(b, secs[i].flags);
        wb_bytes(b, raw + 0x08, 3); /* light_rgb[3] */
        wb_s16(b, secs[i].thrustX);
        wb_s16(b, secs[i].thrustY);
        wb_s16(b, secs[i].thrustZ);
    }

    /* 2. Surfaces flags */
    wb_u16(b, w->count_u16);
    const u8 *surfs = (const u8 *)(uintptr_t)w->head_base;
    for (u32 i = 0; i < w->count_u16; i++) {
        u32 flg = 0;
        memcpy(&flg, surfs + i * 8u, 4);
        wb_u32(b, flg);
    }

    /* 3. SurfOverrideTable */
    if (w->slot_table) {
        const SurfOverrideTable *ov = (const SurfOverrideTable *)(uintptr_t)w->slot_table;
        u32 cnt = ov->count;
        if (cnt > 64u) cnt = 64u;
        wb_u32(b, cnt);
        wb_bytes(b, ov->slots, cnt * sizeof(SurfOverrideSlot));
    } else {
        wb_u32(b, 0u);
    }

    /* 4. Portal & PortalList mutable bits (bounded via sector pairIdx chains) */
    {
        size_t cnt_off = b->len;
        wb_u32(b, 0u);
        u32 n_entries = 0;
        if (wp && wp->portal_lists && wp->portals) {
            const u32 *plst = (const u32 *)(uintptr_t)wp->portal_lists;
            const u8 *port = (const u8 *)(uintptr_t)wp->portals;
            for (u32 s = 0; s < w->cell_count; s++) {
                u32 walk = secs[s].pairIdx;
                if (walk == 0xFFFFu) continue;
                for (u32 guard = 0; guard < 256u; guard++) {
                    u32 cell_val = plst[walk];
                    u16 port_idx = (u16)(cell_val & 0xFFFFu);
                    u8 port_byte0 = port[(u32)port_idx * 2u];
                    wb_u32(b, walk);
                    wb_u32(b, cell_val & 0x20000000u);
                    wb_u16(b, port_idx);
                    wb_u8(b, port_byte0);
                    n_entries++;
                    walk++;
                    if (cell_val & 0x80000000u) break;
                }
            }
        }
        if (!b->err) memcpy(b->data + cnt_off, &n_entries, 4);
    }

    /* 5. WpCtx tint bytes */
    if (wp) {
        wb_u8(b, wp->tint_base_r);
        wb_u8(b, wp->tint_base_g);
        wb_u8(b, wp->tint_base_b);
        wb_u8(b, wp->tint_base_a);
        wb_u8(b, wp->tint_r);
        wb_u8(b, wp->tint_g);
        wb_u8(b, wp->tint_b);
        wb_u8(b, wp->tint_a);
    } else {
        uint8_t z[8] = {0};
        wb_bytes(b, z, 8);
    }

    /* 6. Fog / underwater color_ramp (0x34 B) */
    if (w->color_ramp) {
        wb_u8(b, 1u);
        wb_bytes(b, (const void *)(uintptr_t)w->color_ramp, 0x34u);
    } else {
        wb_u8(b, 0u);
    }

    /* 7. Screen tint flash state */
    if (w->screen_tint_state) {
        wb_u8(b, 1u);
        wb_bytes(b, (const void *)(uintptr_t)w->screen_tint_state, sizeof(Rs3dLoScreenTintFlashObj));
    } else {
        wb_u8(b, 0u);
    }

    wb_end_chunk(b, c);
}

static void write_chunk_THNG(ws_buf_t *b, uint16_t *out_live_count)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    const SithThing *things = (const SithThing *)(uintptr_t)w->things;
    size_t c = wb_begin_chunk(b, "THNG", 1u);

    uint16_t live_cnt = 0;
    for (u32 i = 0; i < w->thing_count; i++) {
        if (things[i].type != 0) live_cnt++;
    }
    if (out_live_count) *out_live_count = live_cnt;

    wb_u16(b, w->thing_count);
    wb_u16(b, w->thing_scan_start);
    wb_s32(b, w->thing_high);
    wb_u16(b, live_cnt);

    for (u32 i = 0; i < w->thing_count; i++) {
        const SithThing *src = &things[i];
        if (src->type == 0) continue;

        /* Normalize a copy with all raw guest pointers zeroed so the file
         * contains zero host/heap addresses. */
        SithThing norm;
        memcpy(&norm, src, sizeof(SithThing));

        int32_t sector_idx = ptr_to_sector_idx(src->inSector.pInSector);
        int32_t parent_idx = ptr_to_thing_idx(src->pParentThing);
        u8 aux_kind = (u8)(src->aux90U.aux90 & 7u);
        int32_t aux88_id = -1;
        if (aux_kind == 1) aux88_id = ptr_to_model_idx(src->aux88U.aux88p);
        else if (aux_kind == 4) aux88_id = ptr_to_sprite_idx(src->aux88U.aux88p);

        int32_t sndclass_idx = ptr_to_soundclass_idx((u32)src->count_s32);
        int32_t cog_idx      = ptr_to_cog_idx((u32)src->pCog);
        int32_t cap_cog_idx  = ptr_to_cog_idx(src->pCaptureCog);
        int32_t animtbl_idx  = ptr_to_animtable_idx((u32)src->pAnimTable);
        int32_t aiclass_idx  = (src->controlType == 2) ? ptr_to_aiclass_idx((u32)src->id_s32) : -1;

        int32_t actor_parent_idx = -1;
        int32_t expl_spawned_idx = -1;
        int32_t sprite_attach_idx = -1;
        int32_t particle_owner_idx = -1;
        if (src->type == SITH_THING_ACTOR || src->type == SITH_THING_CORPSE || src->type == SITH_THING_PLAYER) {
            u32 ap = 0;
            memcpy(&ap, (const u8 *)src + 0x150, 4);
            actor_parent_idx = ptr_to_thing_idx(ap);
            memset((u8 *)&norm + 0x150, 0, 4);
            /* Reset transient voice sound channel */
            s32 neg1 = -1;
            memcpy((u8 *)&norm + 0x180, &neg1, 4);
        } else if (src->type == SITH_THING_EXPLOSION) {
            u32 sp = 0;
            memcpy(&sp, (const u8 *)src + 0x148, 4);
            expl_spawned_idx = ptr_to_thing_idx(sp);
            memset((u8 *)&norm + 0x148, 0, 4);
        } else if (src->type == SITH_THING_SPRITE) {
            sprite_attach_idx = ptr_to_thing_idx(src->flags2U.flags2);
            norm.flags2U.flags2 = 0;
            memset((u8 *)&norm + 0x124, 0, 4); /* transient quad inst */
        } else if (src->type == SITH_THING_PARTICLE) {
            u32 op = 0;
            memcpy(&op, (const u8 *)src + 0x130, 4);
            particle_owner_idx = ptr_to_thing_idx(op);
            memset((u8 *)&norm + 0x130, 0, 8); /* owner + transient table64 handle */
        }

        int32_t path_static_idx = -1;
        uint32_t sub_mask = 0;
        if (src->state_5 == 2 && src->flags3U.flags3 != 0) {
            if (src->p_obj_byte == 0) {
                path_static_idx = ptr_to_path_rec_idx(src->flags3U.flags3);
            } else if (src->numEntries > 0) {
                sub_mask |= WS_TSUB_DYNPATH;
            }
            norm.flags3U.flags3 = 0;
        }

        if (aux_kind == 1 && src->aux88U.aux88p != 0 && src->quetz_v1_or_vec3_array_ptr != 0)
            sub_mask |= WS_TSUB_JOINTS;
        if (src->pSubE0 != 0 || src->puppetEntriesU.puppetEntries != 0)
            sub_mask |= WS_TSUB_PUPPET;
        u32 ub_sz = 0;
        uint8_t ub_kind = thing_userblock_kind(src, &ub_sz);
        if (ub_kind != WS_UB_NONE && ub_sz > 0)
            sub_mask |= WS_TSUB_USERBLK;
        if (aux_kind == 1 && src->aux88U.aux88p != 0 && src->swapEntries != 0)
            sub_mask |= WS_TSUB_SWAPS;

        /* Zero all raw pointer slots in norm */
        norm.inSector.pInSector = 0;
        norm.pParentThing = 0;
        norm.pNextThingInSector = 0;
        norm.pPrevThingInSector = 0;
        norm.pAttachedThing = 0;
        norm.pNextAttachedThing = 0;
        norm.pPrevAttachedThing = 0;
        norm.aux88U.aux88p = 0;
        norm.puppetEntriesU.puppetEntries = 0;
        norm.quetz_v1_or_vec3_array_ptr = 0;
        norm.render_group = 0;
        norm.pSelf = 0;
        norm.count_s32 = 0;
        norm.pCog = 0;
        norm.pCaptureCog = 0;
        norm.pAnimTable = 0;
        norm.pSubE0 = 0;
        norm.pUserBlock = 0;
        norm.swapEntries = 0;
        norm.pShadowNodes = 0;
        if (src->controlType == 2) norm.id_s32 = 0;
        norm.pAIControl = 0;
        norm.mode_code_u8 = 0xFF; /* auto-aim chain rebuilt on load */

        wb_u16(b, (uint16_t)i);
        wb_bytes(b, &norm, sizeof(SithThing));
        wb_s32(b, sector_idx);
        wb_s32(b, parent_idx);
        wb_u8(b, aux_kind);
        wb_s32(b, aux88_id);
        wb_s32(b, sndclass_idx);
        wb_s32(b, cog_idx);
        wb_s32(b, cap_cog_idx);
        wb_s32(b, animtbl_idx);
        wb_s32(b, aiclass_idx);
        wb_s32(b, actor_parent_idx);
        wb_s32(b, expl_spawned_idx);
        wb_s32(b, sprite_attach_idx);
        wb_s32(b, particle_owner_idx);
        wb_s32(b, path_static_idx);
        wb_u32(b, sub_mask);

        if (sub_mask & WS_TSUB_JOINTS) {
            u16 nj = (u16)((*(const u16 *)(uintptr_t)src->aux88U.aux88p) & 0x3Fu);
            wb_u16(b, nj);
            wb_bytes(b, (const void *)(uintptr_t)src->quetz_v1_or_vec3_array_ptr, (size_t)nj * 12u);
        }
        if (sub_mask & WS_TSUB_PUPPET) {
            uint8_t has_e0 = (src->pSubE0 != 0) ? 1u : 0u;
            wb_u8(b, has_e0);
            if (has_e0) wb_bytes(b, (const void *)(uintptr_t)src->pSubE0, 0x0Cu);
            uint8_t has_pup = (src->puppetEntriesU.puppetEntries != 0) ? 1u : 0u;
            wb_u8(b, has_pup);
            if (has_pup) {
                const u8 *pup_raw = (const u8 *)(uintptr_t)src->puppetEntriesU.puppetEntries;
                const RdPuppet *pup = (const RdPuppet *)pup_raw;
                wb_u8(b, pup_raw[0x194]); /* paused byte */
                for (int tr = 0; tr < 4; tr++) {
                    RdPuppetTrack tcopy = pup->tracks[tr];
                    int32_t kf_idx = ptr_to_ktrk_idx(tcopy.u16_array);
                    uint8_t cb_id = puppet_cb_to_enum(tcopy.done_callback);
                    tcopy.u16_array = 0;
                    tcopy.done_callback = 0;
                    wb_bytes(b, &tcopy, sizeof(RdPuppetTrack));
                    wb_s32(b, kf_idx);
                    wb_u8(b, cb_id);
                }
            }
        }
        if (sub_mask & WS_TSUB_USERBLK) {
            wb_u8(b, ub_kind);
            wb_u32(b, ub_sz);
            wb_bytes(b, (const void *)(uintptr_t)src->pUserBlock, ub_sz);
        }
        if (sub_mask & WS_TSUB_SWAPS) {
            const SithMeshSwapModelHdr *mhdr = (const SithMeshSwapModelHdr *)(uintptr_t)src->aux88U.aux88p;
            u16 nsw = (u16)(mhdr->mount_entry_count & 0x3Fu);
            const SithMeshSwapRec *recs = (const SithMeshSwapRec *)(uintptr_t)src->swapEntries;
            wb_u16(b, nsw);
            for (u16 k = 0; k < nsw; k++) {
                int16_t sm = (recs[k].src_model == -1) ? -1 : (int16_t)((u16)recs[k].src_model & 0x7FFFu);
                wb_s16(b, sm);
                wb_s8(b, recs[k].mount_entry_value);
            }
        }
        if (sub_mask & WS_TSUB_DYNPATH) {
            u16 nf = (u16)(u8)src->numEntries;
            wb_u16(b, nf);
            wb_bytes(b, (const void *)(uintptr_t)src->flags3U.flags3, (size_t)nf * 0x18u);
        }
    }

    wb_end_chunk(b, c);
}

static void write_chunk_SIAI(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "SIAI", 1u);
    uint16_t active = 0;
    for (int i = 0; i < 150; i++) {
        if (sithAI_apControlBlocks[i] != 0) active++;
    }
    wb_s16(b, sithAI_lastUsedAIIndex);
    wb_u16(b, active);

    for (int i = 0; i < 150; i++) {
        if (sithAI_apControlBlocks[i] == 0) continue;
        const SithAIControlBlock *src = (const SithAIControlBlock *)(uintptr_t)sithAI_apControlBlocks[i];
        u8 raw[0x310];
        memcpy(raw, src, 0x310);
        SithAIControlBlock *norm = (SithAIControlBlock *)raw;

        int32_t owner_idx   = ptr_to_thing_idx(src->pOwner);
        int32_t aiclass_idx = ptr_to_aiclass_idx(src->ai_class_or_instinct_recs_ptr);
        int32_t frame_idx   = ptr_to_aiframe_idx(src->pFrames);
        int32_t flee_idx    = ptr_to_thing_idx(src->pFleeFromThing);
        int32_t target_idx  = ptr_to_thing_idx(src->pTargetThing);
        int32_t goal_idx    = ptr_to_thing_idx(src->pGoalThing);
        int32_t tx_idx[4];
        for (int k = 0; k < 4; k++) {
            u32 tp = 0;
            memcpy(&tp, (const u8 *)src + 0x2FC + k * 4, 4);
            tx_idx[k] = ptr_to_thing_idx(tp);
            memset(raw + 0x2FC + k * 4, 0, 4);
        }

        uint8_t has_wpnt = (src->pWpntThing != 0) ? 1u : 0u;
        rdVector3 wpnt_pos = {0, 0, 0};
        int32_t wpnt_sec = -1;
        if (has_wpnt) {
            const SithThing *wt = (const SithThing *)(uintptr_t)(u32)src->pWpntThing;
            wpnt_pos = wt->pos;
            wpnt_sec = ptr_to_sector_idx(wt->inSector.pInSector);
        }

        norm->pOwner = 0;
        norm->ai_class_or_instinct_recs_ptr = 0;
        norm->pFrames = 0;
        norm->pFleeFromThing = 0;
        norm->pWpntThing = 0;
        norm->pTargetThing = 0;
        norm->pGoalThing = 0;

        wb_u8(b, (uint8_t)i);
        wb_bytes(b, raw, 0x310);
        wb_s32(b, owner_idx);
        wb_s32(b, aiclass_idx);
        wb_s32(b, frame_idx);
        wb_s32(b, flee_idx);
        wb_s32(b, target_idx);
        wb_s32(b, goal_idx);
        for (int k = 0; k < 4; k++) wb_s32(b, tx_idx[k]);
        wb_u8(b, has_wpnt);
        if (has_wpnt) {
            wb_bytes(b, &wpnt_pos, sizeof(rdVector3));
            wb_s32(b, wpnt_sec);
        }
    }

    /* Awareness events */
    wb_f32(b, sithAIAwareness_numEvents);
    for (int i = 0; i < 32; i++) {
        SithLoKeyRecord rec = key_record_table_cell[i];
        int32_t sec_idx = ptr_to_sector_idx((u32)rec.transmitting_range_s32);
        int32_t thg_idx = ptr_to_thing_idx((u32)rec.thing);
        rec.transmitting_range_s32 = 0;
        rec.thing = 0;
        wb_bytes(b, &rec, sizeof(SithLoKeyRecord));
        wb_s32(b, sec_idx);
        wb_s32(b, thg_idx);
    }

    /* Waypoints (all scalar) */
    wb_bytes(b, ai_waypoint_node_table_60, sizeof(ai_waypoint_node_table_60));
    wb_bytes(b, sithAIUtil_aWpntOwners, sizeof(sithAIUtil_aWpntOwners));
    wb_u32(b, sithAIUtil_activeWpntLayer);

    wb_end_chunk(b, c);
}

static void write_chunk_ANIM(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "ANIM", 1u);
    wb_s16(b, walk_prev_idx_s);
    wb_u16(b, anim_next_id_counter);
    wb_s32(b, ptr_to_anim_slot_idx(g_sithAnimate_pActivePushPullAnim));

    uint16_t active = 0;
    for (int i = 0; i < 48; i++) {
        if (sithAnimate_aAnims[i].flags != 0) active++;
    }
    wb_u16(b, active);

    for (int i = 0; i < 48; i++) {
        const SithActiveAnimEntry *src = &sithAnimate_aAnims[i];
        if (src->flags == 0) continue;
        SithActiveAnimEntry norm = *src;
        u32 flg = (u32)src->flags;
        int32_t sub_id = -1, thing_id = -1, prev_surf_id = -1, ctrl_id = -1;

        if (flg & 0x04000000u) {
            sub_id = ptr_to_cam_slot_idx(src->sub);
            norm.sub = 0;
        } else if (flg & (0x40000000u | 0x10000000u | 0x08000000u | 0x00080000u | 0x00440000u)) {
            sub_id = ptr_to_thing_idx(src->sub);
            norm.sub = 0;
        } else if (flg & 0x00000030u) {
            sub_id = ptr_to_thing_idx(src->sub);
            thing_id = ptr_to_thing_idx(src->thing);
            prev_surf_id = ptr_to_surface_idx((u32)src->prev_surf);
            norm.sub = 0;
            norm.thing = 0;
            norm.prev_surf = 0;
        }

        if ((flg & 0x02400000u) && !(flg & 0x00040000u)) {
            ctrl_id = ptr_to_sector_idx(src->control_ptr_view.sith_player_control_block_ptr);
            norm.control_ptr_view.sith_player_control_block_ptr = 0;
        }

        wb_u8(b, (uint8_t)i);
        wb_bytes(b, &norm, sizeof(SithActiveAnimEntry));
        wb_s32(b, sub_id);
        wb_s32(b, thing_id);
        wb_s32(b, prev_surf_id);
        wb_s32(b, ctrl_id);
    }

    wb_end_chunk(b, c);
}

static void write_chunk_CAMS(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "CAMS", 1u);
    wb_s32(b, ptr_to_cam_slot_idx(player_ctrl_ptr));
    for (int i = 0; i < 8; i++) {
        u8 active_state[0x150];
        memcpy(active_state, &camera_control_slot_table[i], 0x150);
        const SithCameraCtrlSlot *src = &camera_control_slot_table[i];
        int32_t prim_idx = ptr_to_thing_idx((u32)src->primary_focus_thing);
        int32_t sec_idx  = ptr_to_thing_idx((u32)src->secondary_focus_thing);
        u32 psec = 0, phdl = 0;
        memcpy(&psec, (const u8 *)src + 0x18, 4);
        memcpy(&phdl, (const u8 *)src + 0xC8, 4);
        int32_t cam_sec_idx = ptr_to_sector_idx(psec);
        int32_t cam_c8_idx  = ptr_to_sector_idx(phdl);
        memset(active_state + 0x10, 0, 12); /* prim, sec, pSector */
        memset(active_state + 0xC8, 0, 4);  /* hdlC8 */
        wb_bytes(b, active_state, 0x150);
        wb_s32(b, prim_idx);
        wb_s32(b, sec_idx);
        wb_s32(b, cam_sec_idx);
        wb_s32(b, cam_c8_idx);
    }
    wb_bytes(b, &sithCamera_camInfo, sizeof(SithLogoOrientBasis));
    wb_s32(b, ptr_to_sector_idx(sithCamera_pFollowAnchorSector));
    wb_u8(b, sithCamera_bCutsceneCamActive);
    wb_u8(b, sithCamera_bCutsceneDisabled);
    wb_u8(b, sithCamera_bLetterboxActive);
    wb_u8(b, g_sithCamera_bUseRigCamera);
    wb_bytes(b, &sithCamera_vecExtCameraOffset, sizeof(F5Vec3f));
    wb_bytes(b, &sithCamera_vecExtCameraLookOffset, sizeof(F5Vec3f));
    wb_bytes(b, &sithCamera_vecExtCameraPrevLookOffset, sizeof(F5Vec3f));
    wb_bytes(b, &sithCamera_vecFollowAnchor, sizeof(F5Vec3f));
    wb_bytes(b, &sithCamera_vecSmoothFocusPos, sizeof(F5Vec3f));
    wb_bytes(b, camera_cinematic_path_points_first, sizeof(camera_cinematic_path_points_first));
    wb_s32(b, sithCamera_numPathPoints);
    wb_u8(b, sithCamera_bUnderwater);
    wb_u8(b, sithCamera_bTargetLockActive);
    wb_u8(b, sithCamera_bTargetLockMode);
    wb_s32(b, sithCamera_followOffsetMode);
    wb_f32(b, sithCamera_focusFadeAlpha);
    wb_f32(b, g_sithCamera_focusZoomScale);
    wb_f32(b, sithCamera_crawlStartDist);
    wb_f32(b, sithCamera_recenterDelayTimer);
    wb_u8(b, sithCamera_bRecenterPending);
    wb_end_chunk(b, c);
}

/* Encode polymorphic COG wait target (status byte + u32 target + s32 sig) */
static void encode_cog_wait(u8 status, u32 target, s32 sig,
                            int32_t *out_a, int32_t *out_b)
{
    *out_a = (int32_t)target;
    *out_b = sig;
    switch (status) {
        case 4: case 7: case 9: case 11: /* SithThing* */
            *out_a = ptr_to_thing_idx(target);
            break;
        case 5: { /* RdPuppetTrack* + KtrkEntry* */
            int32_t tidx = -1;
            int8_t tridx = -1;
            ptr_to_puppet_track_id(target, &tidx, &tridx);
            *out_a = (tidx >= 0 && tridx >= 0) ? ((tidx << 4) | (tridx & 0xF)) : -1;
            *out_b = ptr_to_ktrk_idx((u32)sig);
            break;
        }
        case 6: /* transient AudioChanSlot* -> resume immediately on load */
            *out_a = -1;
            break;
        default:
            break;
    }
}

static void decode_cog_wait(u8 *io_status, int32_t a, int32_t b,
                            u32 *out_target, s32 *out_sig)
{
    *out_target = (u32)a;
    *out_sig = b;
    switch (*io_status) {
        case 4: case 7: case 9: case 11:
            *out_target = thing_idx_to_ptr(a);
            if (*out_target == 0) *io_status = 1; /* resume if thing missing */
            break;
        case 5: {
            u32 tp = (a >= 0) ? puppet_track_id_to_ptr(a >> 4, (int8_t)(a & 0xF)) : 0;
            u32 kp = ktrk_idx_to_ptr(b);
            if (tp && kp) {
                *out_target = tp;
                *out_sig = (s32)kp;
            } else {
                *io_status = 1;
                *out_target = 0;
                *out_sig = 0;
            }
            break;
        }
        case 6: /* transient sound wait: resume COG cleanly */
            *io_status = 1;
            *out_target = 0;
            break;
        default:
            break;
    }
}

static void write_chunk_COGS(ws_buf_t *b)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    size_t c = wb_begin_chunk(b, "COGS", 1u);

    wb_bytes(b, WS_COG_GLOBAL_REGS, 16u * sizeof(f32));
    wb_s32(b, ptr_to_cog_idx(g_sithCog_pUiControlCog));
    wb_u8(b, cog_level_reset_gate_flag);
    wb_s8(b, cog_last_dispatched_msg_type);
    wb_f32(b, mode_adv_timer_f);

    wb_u16(b, w->cog_count);
    const u16 *offs = (const u16 *)(uintptr_t)w->cog_offsets;
    for (u32 i = 0; i < w->cog_count; i++) {
        u32 rec_va = w->cog_nodes + (u32)offs[i];
        const u8 *rec = (const u8 *)(uintptr_t)rec_va;
        u8 sym_count = rec[0x01];
        u16 tile_id = 0, cog_id = 0;
        memcpy(&tile_id, rec + 0x02, 2);
        memcpy(&cog_id,  rec + 0x1A, 2);

        u8 hdr[0x60];
        memcpy(hdr, rec, 0x60);

        /* Convert top-level wait target (+0x08) and target_sig (+0x0C) */
        u8 status = rec[0x05];
        u32 targ = 0; s32 sig = 0;
        memcpy(&targ, rec + 0x08, 4);
        memcpy(&sig,  rec + 0x0C, 4);
        int32_t wa = 0, wb_val = 0;
        encode_cog_wait(status, targ, sig, &wa, &wb_val);
        memset(hdr + 0x08, 0, 8);

        /* Convert saved_stack_val (+0x1C) if it's a sym_vals pointer */
        u8 stack_saved = rec[0x11];
        u8 stack_type  = rec[0x19];
        u32 sval = 0;
        memcpy(&sval, rec + 0x1C, 4);
        int32_t sval_mode = 0; /* 0=raw, 1=sym_vals byte offset, 2=ZERO_VEC */
        u32 sym_vals_va = rec_va + 0x60u + (((u32)sym_count + 3u) & ~3u);
        u32 sym_vals_end = sym_vals_va + (u32)sym_count * 4u;
        if (stack_saved && (stack_type == 5 || stack_type == 6)) {
            if (sval == WS_COG_ZERO_VEC_VA) {
                sval_mode = 2;
                sval = 0;
            } else if (sval >= sym_vals_va && sval < sym_vals_end) {
                sval_mode = 1;
                sval -= sym_vals_va;
            }
        }
        memcpy(hdr + 0x1C, &sval, 4);

        /* Convert active callstack[0..depth-1] wait targets at +0x40..+0x5F */
        u8 depth = rec[0x10];
        if (depth > 4) depth = 4;
        int32_t cs_a[4] = {0, 0, 0, 0};
        for (int f = 0; f < 4; f++) {
            u32 w0 = 0, w1 = 0;
            memcpy(&w0, rec + 0x40 + f * 8, 4);
            memcpy(&w1, rec + 0x44 + f * 8, 4);
            if (f < depth) {
                u8 fst = (u8)((w0 >> 8) & 0xFFu);
                int32_t dummy_b = 0;
                encode_cog_wait(fst, w1, 0, &cs_a[f], &dummy_b);
            }
            memset(hdr + 0x44 + f * 8, 0, 4);
        }

        wb_u8(b, sym_count);
        wb_u16(b, tile_id);
        wb_u16(b, cog_id);
        wb_bytes(b, hdr, 0x60);
        wb_s32(b, wa);
        wb_s32(b, wb_val);
        wb_u8(b, (uint8_t)sval_mode);
        for (int f = 0; f < 4; f++) wb_s32(b, cs_a[f]);
        if (sym_count > 0) {
            wb_bytes(b, rec + 0x60, sym_count);
            wb_bytes(b, (const void *)(uintptr_t)sym_vals_va, (size_t)sym_count * 4u);
        }
    }

    wb_end_chunk(b, c);
}

static void write_chunk_TIMR(ws_buf_t *b)
{
    size_t c = wb_begin_chunk(b, "TIMR", 1u);
    /* Periodic callback slot 3 (sithAIAwareness_Update) last_t */
    wb_u32(b, delayed_timer_callback_entries[3].last_t);

    /* Walk sithEvent_pFirstQueuedEvent sorted list */
    size_t cnt_off = b->len;
    wb_u16(b, 0u);
    uint16_t cnt = 0;
    const TimerRecord *node = (const TimerRecord *)(uintptr_t)(u32)sithEvent_pFirstQueuedEvent;
    for (int guard = 0; node != NULL && guard < 64; guard++) {
        wb_u32(b, node->period);  /* deadline ms */
        wb_s32(b, node->last_t);  /* event_type (4) */
        wb_bytes(b, node->c_memcpy_u8, 0x10u);
        cnt++;
        node = (const TimerRecord *)(uintptr_t)node->next;
    }
    if (!b->err) memcpy(b->data + cnt_off, &cnt, 2);

    wb_end_chunk(b, c);
}

/* =========================================================================
 * Capture Live World -> File
 * ========================================================================= */

static uint16_t count_treasures_bitmap(const u8 bm[0x16])
{
    uint16_t total = 0;
    for (int i = 0; i < 0x16; i++) {
        u8 v = bm[i];
        while (v) { total += (v & 1u); v >>= 1; }
    }
    return total;
}

static int worldsnap_capture_to_file(const char *path, char *err_buf, size_t err_sz,
                                     pc_worldsnap_hdr_t *out_hdr)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    WpCtx *wp = F5_PTR_GET(wp_ctx_ptr, WpCtx);
    if (!w || !w->things || !wp || !cur_actor_ptr) {
        if (err_buf) snprintf(err_buf, err_sz, "world not loaded");
        return -1;
    }
    u32 player_va = *F5_PTR_GET(cur_actor_ptr, u32);
    if (!player_va) {
        if (err_buf) snprintf(err_buf, err_sz, "player not active");
        return -1;
    }
    if (title_timeout_flag != 0 || cog_level_reset_gate_flag == 0 ||
        sithCog_cutsceneSkipCountdown != -1 || rectsup_gate_f > 0.0f ||
        sithCamera_bCutsceneCamActive != 0 || g_engine_game_state.mode_advance_flag != 0 ||
        scene_entry_timer_f >= 0.0f) {
        if (err_buf) snprintf(err_buf, err_sz, "cannot save during loading/transition/death");
        return -1;
    }
    if (sithCamera_bCutsceneDisabled != 0 || sithCamera_bLetterboxActive != 0) {
        if (err_buf) snprintf(err_buf, err_sz, "cannot save during cutscene");
        return -1;
    }
    if (scene_mode_progress_latch == SCENE_PAUSE_STATE_ENTERING_MENU) {
        if (err_buf) snprintf(err_buf, err_sz, "wait for pause menu transition");
        return -1;
    }

    ws_buf_t b;
    wb_init(&b);
    /* Reserve space for 128-byte header */
    pc_worldsnap_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    wb_bytes(&b, &hdr, sizeof(hdr));

    uint16_t live_things = 0;
    write_chunk_TIME(&b);
    write_chunk_GSTA(&b);
    write_chunk_INVT(&b);
    write_chunk_PLAY(&b);
    write_chunk_WRLD(&b);
    write_chunk_THNG(&b, &live_things);
    write_chunk_SIAI(&b);
    write_chunk_ANIM(&b);
    write_chunk_CAMS(&b);
    write_chunk_COGS(&b);
    write_chunk_TIMR(&b);

    if (b.err) {
        wb_free(&b);
        if (err_buf) snprintf(err_buf, err_sz, "out of memory serializing world");
        return -1;
    }

    const SithThing *player = (const SithThing *)(uintptr_t)player_va;
    memcpy(hdr.magic, PC_WORLDSNAP_MAGIC, 8);
    hdr.version = PC_WORLDSNAP_VERSION;
    hdr.level_id = (uint32_t)mode_cell_ptr;
    hdr.game_time_ms = (gate_thresh_f > 0.0f) ? (uint32_t)gate_thresh_f : 0u;
    hdr.cur_frame = sithTime_curFrame;
    hdr.player_hp = (player->health > 0.0f) ? (uint16_t)player->health : 0u;
    hdr.player_max_hp = (player->maxHealth > 0.0f) ? (uint16_t)player->maxHealth : 0u;
    hdr.treasures_found = count_treasures_bitmap(g_engine_game_state.bitfield10);
    hdr.active_things = live_things;
    hdr.payload_len = (uint32_t)(b.len - sizeof(hdr));
    hdr.payload_crc32 = ws_crc32(b.data + sizeof(hdr), hdr.payload_len);
    snprintf(hdr.level_name, sizeof(hdr.level_name), "%s",
             pc_worldsnap_level_name(hdr.level_id));
    memcpy(b.data, &hdr, sizeof(hdr));

    if (ws_atomic_write(path, b.data, b.len) != 0) {
        wb_free(&b);
        if (err_buf) snprintf(err_buf, err_sz, "write failed: %s", path);
        return -1;
    }
#ifdef __DREAMCAST__
    b.data = NULL; /* ahora es del hilo que la comprime */
#endif

    fprintf(stderr,
            "[pc_worldsnap] SAVED %s (%.1f KiB, L%02u %s, t=%.1fs, HP=%u/%u, things=%u)\n",
            path, (double)b.len / 1024.0, hdr.level_id, hdr.level_name,
            (double)hdr.game_time_ms / 1000.0, hdr.player_hp, hdr.player_max_hp,
            hdr.active_things);
    if (out_hdr) *out_hdr = hdr;
    wb_free(&b);
    return 0;
}

/* =========================================================================
 * Chunk Readers & World Hydration
 * ========================================================================= */

static int read_chunk_TIME(ws_rd_t *r)
{
    gate_thresh_f               = wr_f32(r);
    time_accum_f                = wr_f32(r);
    frame_dt                    = wr_f32(r);
    sithTime_deltaMsecFloat     = wr_f32(r);
    sithTime_invDeltaSeconds    = wr_f32(r);
    sithTime_curFrame           = wr_u32(r);
    sithPuppet_animMatrixFrameSeq = wr_u32(r);
    return !r->err;
}

static int read_chunk_GSTA(ws_rd_t *r)
{
    EngineGameState saved;
    if (!wr_bytes(r, &saved, sizeof(EngineGameState))) return 0;
    /* Preserve current host Expansion Pak flag & pad_ready_flag, restore gameplay fields */
    u8 cur_alt = g_engine_game_state.alt_mode_flag;
    u8 cur_pad_rdy = g_engine_game_state.pad_ready_flag;
    u32 cur_opt = g_engine_game_state.opt_flags.w;
    memcpy(&g_engine_game_state, &saved, sizeof(EngineGameState));
    g_engine_game_state.alt_mode_flag = cur_alt;
    g_engine_game_state.pad_ready_flag = cur_pad_rdy;
    g_engine_game_state.opt_flags.w = cur_opt;
    g_engine_game_state.mode_advance_flag = 0;

    wr_bytes(r, g_hud_saved_quick_slots, 3);
    hud_config_dirty_flag = 1; /* force HUD quick-slot refresh */
    (void)wr_u8(r);
    g_sithOverlayMap_minUnseenHintIdx = wr_s32(r);
    return !r->err;
}

static int read_chunk_INVT(ws_rd_t *r)
{
    uint8_t has_tbl = wr_u8(r);
    if (has_tbl) {
        SithInventorySlotTable tmp;
        if (!wr_bytes(r, &tmp, sizeof(tmp))) return 0;
        if (slot_state_tbl_ptr)
            memcpy((void *)(uintptr_t)slot_state_tbl_ptr, &tmp, sizeof(tmp));
    }
    uint8_t has_desc = wr_u8(r);
    if (has_desc) {
        u8 *base = (u8 *)(uintptr_t)slot_desc_res_ptr;
        for (int i = 0; i < 128; i++) {
            u16 flg = wr_u16(r);
            if (base) memcpy(base + i * 0x10, &flg, 2);
        }
    }
    return !r->err;
}

static int read_chunk_PLAY(ws_rd_t *r)
{
    for (int i = 0; i < 24; i++)
        actor_rec_ptr_arr[i] = thing_idx_to_ptr(wr_s32(r));
    sithPlayer_numPlayers          = wr_u8(r);
    sithPlayer_curActorSlotIdx     = wr_u8(r);
    if (sithPlayer_curActorSlotIdx >= 24) sithPlayer_curActorSlotIdx = 0;
    F5_PTR_SET(cur_actor_ptr, F5_PTR_CELL(u32), &actor_rec_ptr_arr[sithPlayer_curActorSlotIdx]);
    sithPlayer_bDyingResetPending  = wr_u8(r);
    sithPlayer_bSplashBubblePending = wr_s8(r);
    dt_accum_f                     = wr_f32(r);
    sithPlayer_pendingActionState  = wr_s32(r);
    float_ramp_f                   = wr_f32(r);

    obj_state171_w                           = wr_s32(r);
    actor_deadline_a_f                       = wr_f32(r);
    actor_deadline_b_f                       = wr_f32(r);
    weapon_update_input_gate_flag            = wr_u8(r);
    weapon_aim_input_gate_flag               = wr_u8(r);
    held_weapon_input_gate_flag_a            = wr_u8(r);
    sithWeapon_playerWhipHolsterSwapRefNum   = wr_s8(r);
    sithWeapon_playerPistolHolsterSwapRefNum = wr_s8(r);
    sithWeapon_playerBackHolsterSwapRefNum   = wr_s8(r);

    whip_target_thing_ptr       = thing_idx_to_ptr(wr_s32(r));
    sithWhip_pSwingTargetThing  = thing_idx_to_ptr(wr_s32(r));
    sithWhip_pClimbTargetThing  = thing_idx_to_ptr(wr_s32(r));
    whip_climb_mode_flags       = wr_s32(r);
    jump_height_ref_f           = wr_f32(r);
    whip_climb_finished_flag    = wr_u8(r);
    sith_whip_search_whip_flag  = wr_u8(r);

    jewel_fly_target_thing_ptr               = thing_idx_to_ptr(wr_s32(r));
    g_sithPlayerControls_pBoardedVehicleThing = thing_idx_to_ptr(wr_s32(r));
    claimed_actor_pp                         = thing_idx_to_ptr(wr_s32(r));
    actor_probe_result_w                     = thing_idx_to_ptr(wr_s32(r));
    sithPlayerControls_pStickyTargetThing    = thing_idx_to_ptr(wr_s32(r));
    target_sticky_lock_pp                    = thing_idx_to_ptr(wr_s32(r));
    sithPlayerActions_pCurClimbSurface       = surface_idx_to_ptr(wr_s32(r));
    sithPlayerActions_pCurCollidedSurface    = surface_idx_to_ptr(wr_s32(r));
    g_sithPlayer_climbHitSector              = sector_idx_to_ptr(wr_s32(r));
    {
        int32_t pt_thing = wr_s32(r);
        int8_t pt_track  = wr_s8(r);
        g_sithPlayerControls_pPushPullPuppetTrack = puppet_track_id_to_ptr(pt_thing, pt_track);
    }
    sithPlayerActions_bJewelFlying           = wr_u8(r);
    sithPlayerActions_jewelFlyPuppetTrack    = wr_s32(r);
    slot_scale_stage_cell                    = wr_s32(r);
    sithPlayerActions_msecLastActivateTime   = wr_u32(r);
    sithPlayerActions_climbProbeFlags        = wr_s32(r);
    wr_bytes(r, &sithPlayerActions_vecClimbWallNormal, sizeof(F5Vec3f));
    sithPlayerActions_climbLedgeDist         = wr_f32(r);
    puppet_climb_move_code                   = wr_s32(r);
    sithPlayerControls_bClimbHandToggle      = wr_u8(r);
    g_sithPlayerControls_bPullingObject      = wr_u8(r);
    actor_flt_timer_f                        = wr_f32(r);
    actor_button_state_timer_seconds         = wr_f32(r);
    sith_player_controls_puppet_ptr_value    = wr_u8(r);
    g_sithPlayerControls_climbProbeState     = wr_u32(r);
    sithPlayerControls_bActorClaimed         = wr_u8(r);

    wr_bytes(r, &sithVehicleControls_raftPaddleState, sizeof(HangState));
    sithVehicleControls_secRaftRowStartTime  = wr_f32(r);
    wr_bytes(r, &sithVehicleControls_mineCarMoveCtrl, sizeof(MoveCtrl));
    sithVehicleControls_bMineCarMoving       = wr_s32(r);
    jeep_move_state_byte_a                   = wr_u8(r);
    jeep_move_state_byte_b                   = wr_u8(r);
    sithVehicleControls_bJeepDismountBlocked = wr_u8(r);
    sithVehicleControls_bRaftExitBlocked     = wr_u8(r);
    sithVehicleControls_paddleSide           = wr_s32(r);
    g_sithVehicleControls_raftRowingActive   = wr_u8(r);
    return !r->err;
}

static int read_chunk_WRLD(ws_rd_t *r)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    WpCtx *wp = F5_PTR_GET(wp_ctx_ptr, WpCtx);

    u16 n_secs = wr_u16(r);
    if (n_secs != w->cell_count) return 0;
    SithSectorRec *secs = (SithSectorRec *)(uintptr_t)w->cells;
    for (u32 i = 0; i < n_secs; i++) {
        u8 *raw = (u8 *)&secs[i];
        secs[i].flags = wr_u16(r);
        wr_bytes(r, raw + 0x08, 3);
        secs[i].thrustX = wr_s16(r);
        secs[i].thrustY = wr_s16(r);
        secs[i].thrustZ = wr_s16(r);
        secs[i].pFirstThingInSector = 0;
    }

    u16 n_surfs = wr_u16(r);
    if (n_surfs != w->count_u16) return 0;
    u8 *surfs = (u8 *)(uintptr_t)w->head_base;
    for (u32 i = 0; i < n_surfs; i++) {
        u32 flg = wr_u32(r);
        memcpy(surfs + i * 8u, &flg, 4);
    }

    u32 ov_cnt = wr_u32(r);
    if (ov_cnt > 64u) return 0;
    if (w->slot_table) {
        SurfOverrideTable *ov = (SurfOverrideTable *)(uintptr_t)w->slot_table;
        ov->count = ov_cnt;
        if (ov_cnt > 0)
            wr_bytes(r, ov->slots, ov_cnt * sizeof(SurfOverrideSlot));
    } else if (ov_cnt > 0) {
        return 0;
    }

    u32 n_port_ents = wr_u32(r);
    u32 *plst = (wp && wp->portal_lists) ? (u32 *)(uintptr_t)wp->portal_lists : NULL;
    u8 *port  = (wp && wp->portals)      ? (u8 *)(uintptr_t)wp->portals      : NULL;
    for (u32 k = 0; k < n_port_ents; k++) {
        u32 walk = wr_u32(r);
        u32 bit29 = wr_u32(r);
        u16 pidx = wr_u16(r);
        u8 pbyte = wr_u8(r);
        if (plst) plst[walk] = (plst[walk] & ~0x20000000u) | (bit29 & 0x20000000u);
        if (port) port[(u32)pidx * 2u] = pbyte;
    }

    u8 tb_r = wr_u8(r), tb_g = wr_u8(r), tb_b = wr_u8(r), tb_a = wr_u8(r);
    u8 t_r  = wr_u8(r), t_g  = wr_u8(r), t_b  = wr_u8(r), t_a  = wr_u8(r);
    if (wp) {
        wp->tint_base_r = tb_r; wp->tint_base_g = tb_g;
        wp->tint_base_b = tb_b; wp->tint_base_a = tb_a;
        wp->tint_r = t_r; wp->tint_g = t_g;
        wp->tint_b = t_b; wp->tint_a = t_a;
    }

    if (wr_u8(r)) {
        u8 tmp[0x34];
        if (!wr_bytes(r, tmp, 0x34)) return 0;
        if (w->color_ramp) memcpy((void *)(uintptr_t)w->color_ramp, tmp, 0x34);
    }
    if (wr_u8(r)) {
        Rs3dLoScreenTintFlashObj tmp;
        if (!wr_bytes(r, &tmp, sizeof(tmp))) return 0;
        if (w->screen_tint_state)
            memcpy((void *)(uintptr_t)w->screen_tint_state, &tmp, sizeof(tmp));
    }

    return !r->err;
}

static int read_chunk_THNG(ws_rd_t *r)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    SithThing *things = (SithThing *)(uintptr_t)w->things;

    u16 n_things = wr_u16(r);
    u16 scan_start = wr_u16(r);
    s32 thing_high = wr_s32(r);
    u16 live_cnt = wr_u16(r);
    if (n_things != w->thing_count || scan_start != w->thing_scan_start)
        return 0;

    /* 1. Cleanly free EVERY initial boot-spawned thing in the fresh level.
     * Clear sector/attachment/COG links first so sithThing_FreeThing cannot
     * fire stray detached/exited COG messages or water splashes during teardown. */
    for (u32 i = 0; i < w->thing_count; i++) {
        if (things[i].type != 0) {
            things[i].inSector.pInSector = 0;
            things[i].pNextThingInSector = 0;
            things[i].pPrevThingInSector = 0;
            things[i].attachFlags = 0;
            things[i].pAttachedThing = 0;
            things[i].pNextAttachedThing = 0;
            things[i].pPrevAttachedThing = 0;
            things[i].pCog = 0;
            things[i].pCaptureCog = 0;
            if (things[i].pUserBlock != 0) {
                heap_free((void *)(uintptr_t)things[i].pUserBlock);
                things[i].pUserBlock = 0;
            }
            sithThing_FreeThing((s32)(u32)(uintptr_t)&things[i]);
        }
    }
    /* Clear sector thing lists before rebuilding */
    SithSectorRec *secs = (SithSectorRec *)(uintptr_t)w->cells;
    for (u32 s = 0; s < w->cell_count; s++)
        secs[s].pFirstThingInSector = 0;

    /* 2. Pass 1: hydrate all live things + dynamic sub-allocations */
    for (u16 n = 0; n < live_cnt; n++) {
        u16 idx = wr_u16(r);
        SithThing tmp;
        if (!wr_bytes(r, &tmp, sizeof(SithThing))) return 0;
        if (idx >= w->thing_count) return 0;

        int32_t sector_idx         = wr_s32(r);
        int32_t parent_idx         = wr_s32(r);
        u8      aux_kind           = wr_u8(r);
        int32_t aux88_id           = wr_s32(r);
        int32_t sndclass_idx       = wr_s32(r);
        int32_t cog_idx            = wr_s32(r);
        int32_t cap_cog_idx        = wr_s32(r);
        int32_t animtbl_idx        = wr_s32(r);
        int32_t aiclass_idx        = wr_s32(r);
        int32_t actor_parent_idx   = wr_s32(r);
        int32_t expl_spawned_idx   = wr_s32(r);
        int32_t sprite_attach_idx  = wr_s32(r);
        int32_t particle_owner_idx = wr_s32(r);
        int32_t path_static_idx    = wr_s32(r);
        u32     sub_mask           = wr_u32(r);

        SithThing *dst = &things[idx];
        memcpy(dst, &tmp, sizeof(SithThing));
        dst->idx = idx;
        dst->pSelf = (u32)(uintptr_t)dst;
        dst->inSector.pInSector = sector_idx_to_ptr(sector_idx);
        dst->pParentThing       = thing_idx_to_ptr(parent_idx);
        dst->count_s32          = (s32)soundclass_idx_to_ptr(sndclass_idx);
        dst->pCog               = (s32)cog_idx_to_ptr(cog_idx);
        dst->pCaptureCog        = cog_idx_to_ptr(cap_cog_idx);
        dst->pAnimTable         = (s32)animtable_idx_to_ptr(animtbl_idx);
        if (dst->controlType == 2)
            dst->id_s32 = (s32)aiclass_idx_to_ptr(aiclass_idx);

        /* Restore aux88 render attachment by kind */
        if (aux_kind == 1) {
            u32 mp = model_idx_to_ptr(aux88_id);
            u8 saved_aux90 = dst->aux90U.aux90;
            u8 saved_shadow_a = dst->shadowAlpha;
            u8 saved_tint[3] = { dst->tintRgb[0], dst->tintRgb[1], dst->tintRgb[2] };
            u8 saved_alpha = dst->alpha;
            if (mp) {
                aux88_kind1_record_rand_init(&dst->aux88U, mp);
                dst->aux90U.aux90 = (u8)((saved_aux90 & ~0x07u) | 1u);
                dst->shadowAlpha = saved_shadow_a;
                dst->tintRgb[0] = saved_tint[0];
                dst->tintRgb[1] = saved_tint[1];
                dst->tintRgb[2] = saved_tint[2];
                dst->alpha = saved_alpha;
                obj_group_nodes_init(dst);
            } else {
                dst->aux90U.aux90 = 0;
            }
        } else if (aux_kind == 4) {
            u32 sp = sprite_idx_to_ptr(aux88_id);
            dst->aux88U.aux88p = sp;
            dst->aux90U.aux90 = sp ? 4u : 0u;
        } else if (aux_kind == 5) {
            /* Transient particle FX: re-initialize handle cleanly if active */
            dst->aux90U.aux90 = 0;
            if (dst->type == SITH_THING_PARTICLE) {
                s32 saved_life = dst->msecLifeLeft;
                sithParticle_Initalize(dst);
                dst->msecLifeLeft = saved_life;
            }
        } else if (aux_kind == 6) {
            /* Transient polyline beam/whip trail: clear safely */
            dst->aux90U.aux90 = 0;
            dst->aux88U.aux88p = 0;
        }

        /* Type-specific pointers */
        if (dst->type == SITH_THING_ACTOR || dst->type == SITH_THING_CORPSE || dst->type == SITH_THING_PLAYER) {
            u32 ap = thing_idx_to_ptr(actor_parent_idx);
            memcpy((u8 *)dst + 0x150, &ap, 4);
        } else if (dst->type == SITH_THING_EXPLOSION) {
            u32 sp = thing_idx_to_ptr(expl_spawned_idx);
            memcpy((u8 *)dst + 0x148, &sp, 4);
        } else if (dst->type == SITH_THING_SPRITE) {
            dst->flags2U.flags2 = thing_idx_to_ptr(sprite_attach_idx);
        } else if (dst->type == SITH_THING_PARTICLE) {
            u32 op = thing_idx_to_ptr(particle_owner_idx);
            memcpy((u8 *)dst + 0x130, &op, 4);
        }

        if (dst->state_5 == 2 && dst->p_obj_byte == 0 && path_static_idx >= 0) {
            dst->flags3U.flags3 = path_rec_idx_to_ptr(path_static_idx);
        }

        /* Sub-blocks */
        if (sub_mask & WS_TSUB_JOINTS) {
            u16 nj = wr_u16(r);
            size_t jbytes = (size_t)nj * 12u;
            if (dst->aux88U.aux88p != 0 && nj > 0) {
                aux88_attach_table_lazy_alloc((u32 *)&dst->aux88U);
                if (dst->quetz_v1_or_vec3_array_ptr) {
                    u16 live_nj = (u16)((*(const u16 *)(uintptr_t)dst->aux88U.aux88p) & 0x3Fu);
                    if (live_nj == nj) {
                        wr_bytes(r, (void *)(uintptr_t)dst->quetz_v1_or_vec3_array_ptr, jbytes);
                    } else {
                        u8 *skip = (u8 *)malloc(jbytes);
                        if (!skip || !wr_bytes(r, skip, jbytes)) { free(skip); return 0; }
                        free(skip);
                    }
                } else {
                    return 0;
                }
            } else if (jbytes > 0) {
                u8 *skip = (u8 *)malloc(jbytes);
                if (!skip || !wr_bytes(r, skip, jbytes)) { free(skip); return 0; }
                free(skip);
            }
        }
        if (sub_mask & WS_TSUB_PUPPET) {
            uint8_t has_e0 = wr_u8(r);
            if (has_e0) {
                void *blk = heap_alloc(0x0Cu, 0);
                if (!blk) return 0;
                dst->pSubE0 = (u32)(uintptr_t)blk;
                if (!wr_bytes(r, blk, 0x0Cu)) return 0;
            }
            uint8_t has_pup = wr_u8(r);
            if (has_pup) {
                sub88_child_block_alloc_link((s32)(u32)(uintptr_t)&dst->aux88U);
                u8 *pup_raw = (u8 *)(uintptr_t)dst->puppetEntriesU.puppetEntries;
                RdPuppet *pup = (RdPuppet *)pup_raw;
                if (!pup) return 0;
                pup_raw[0x194] = wr_u8(r);
                for (int tr = 0; tr < 4; tr++) {
                    if (!wr_bytes(r, &pup->tracks[tr], sizeof(RdPuppetTrack))) return 0;
                    int32_t kf_idx = wr_s32(r);
                    uint8_t cb_id  = wr_u8(r);
                    u32 kptr = ktrk_idx_to_ptr(kf_idx);
                    pup->tracks[tr].u16_array = kptr;
                    pup->tracks[tr].done_callback = puppet_enum_to_cb(cb_id);
                    if (pup->tracks[tr].flags != 0 && kptr != 0 && w->paged_cache != 0) {
                        paged_file_cache_load((void *)(uintptr_t)w->paged_cache,
                                              (void *)(uintptr_t)kptr);
                    }
                }
            }
        }
        if (sub_mask & WS_TSUB_USERBLK) {
            uint8_t ub_kind = wr_u8(r);
            u32 ub_sz = wr_u32(r);
            (void)ub_kind;
            if (ub_sz > 0x1000u) return 0;
            void *ub = heap_alloc(ub_sz, 0);
            if (!ub) return 0;
            if (!wr_bytes(r, ub, ub_sz)) return 0;
            dst->pUserBlock = (u32)(uintptr_t)ub;
        }
        if (sub_mask & WS_TSUB_SWAPS) {
            u16 nsw = wr_u16(r);
            for (u16 k = 0; k < nsw; k++) {
                int16_t sm = wr_s16(r);
                int8_t mv  = wr_s8(r);
                if (sm >= 0 && dst->aux88U.aux88p != 0) {
                    u32 src_mp = model_idx_to_ptr((int32_t)sm);
                    if (src_mp) {
                        sithThing_AddSwapEntry(dst, ~(s32)k,
                                               (void *)(uintptr_t)src_mp, ~(s32)(u8)mv);
                    }
                }
            }
        }
        if (sub_mask & WS_TSUB_DYNPATH) {
            u16 nf = wr_u16(r);
            size_t pbytes = (size_t)nf * 0x18u;
            if (nf > 0) {
                void *pf = heap_alloc((u32)pbytes, 0);
                if (!pf) return 0;
                if (!wr_bytes(r, pf, pbytes)) return 0;
                dst->flags3U.flags3 = (u32)(uintptr_t)pf;
                dst->p_obj_byte = 1;
            }
        }
    }

    /* 3. Rebuild thing free-slot stack & watermark via engine helper */
    sithThing_InitializeWorldThings();
    (void)thing_high;

    /* 4. Pass 2: rebuild sector linked lists, attachment lists, and auto-aim targets */
    for (u32 i = 0; i < w->thing_count; i++) {
        SithThing *t = &things[i];
        if (t->type == 0) continue;

        /* Insert into sector's doubly-linked list without triggering COG/water SFX */
        if (t->inSector.pInSector != 0) {
            SithSectorRec *sec = (SithSectorRec *)(uintptr_t)t->inSector.pInSector;
            u32 head_va = sec->pFirstThingInSector;
            t->pNextThingInSector = head_va;
            t->pPrevThingInSector = 0;
            if (head_va != 0)
                ((SithThing *)(uintptr_t)head_va)->pPrevThingInSector = (u32)(uintptr_t)t;
            sec->pFirstThingInSector = (u32)(uintptr_t)t;
        }

        /* Rebuild thing-to-thing attachment lists (attachFlags & 6: THING | THINGFACE) */
        if (t->attachFlags & 6u) {
            u32 parent_idx = (u32)(t->surfIdxU.surfIdx_h & 0xFFFu);
            if (parent_idx < w->thing_count && things[parent_idx].type != 0 && parent_idx != i) {
                SithThing *par = &things[parent_idx];
                u32 head_va = par->pAttachedThing;
                t->pNextAttachedThing = head_va;
                t->pPrevAttachedThing = 0;
                if (head_va != 0)
                    ((SithThing *)(uintptr_t)head_va)->pPrevAttachedThing = (u32)(uintptr_t)t;
                par->pAttachedThing = (u32)(uintptr_t)t;
            } else {
                t->attachFlags &= ~6u;
            }
        }

        /* Register enemy auto-aim targets */
        if (t->type == SITH_THING_ACTOR) {
            sithPlayerControls_AddAutoAimTarget(t);
        }
    }

    return !r->err;
}

static int read_chunk_SIAI(ws_rd_t *r)
{
    /* Reset AI pool cleanly */
    sithAI_ResetAllAIs();

    s16 last_used = wr_s16(r);
    u16 active = wr_u16(r);
    if (active > 150u) return 0;

    uint8_t used_mask[150];
    memset(used_mask, 0, sizeof(used_mask));

    for (u16 n = 0; n < active; n++) {
        u8 slot = wr_u8(r);
        u8 raw[0x310];
        if (!wr_bytes(r, raw, 0x310)) return 0;
        if (slot >= 150u) return 0;

        int32_t owner_idx   = wr_s32(r);
        int32_t aiclass_idx = wr_s32(r);
        int32_t frame_idx   = wr_s32(r);
        int32_t flee_idx    = wr_s32(r);
        int32_t target_idx  = wr_s32(r);
        int32_t goal_idx    = wr_s32(r);
        int32_t tx_idx[4];
        for (int k = 0; k < 4; k++) tx_idx[k] = wr_s32(r);
        uint8_t has_wpnt = wr_u8(r);
        rdVector3 wpnt_pos = {0, 0, 0};
        int32_t wpnt_sec = -1;
        if (has_wpnt) {
            if (!wr_bytes(r, &wpnt_pos, sizeof(rdVector3))) return 0;
            wpnt_sec = wr_s32(r);
        }

        SithAIControlBlock *ai = (SithAIControlBlock *)heap_alloc(0x310u, 0);
        if (!ai) return 0;
        memcpy(ai, raw, 0x310u);
        ai->aiIdx = slot;
        ai->pOwner = thing_idx_to_ptr(owner_idx);
        ai->ai_class_or_instinct_recs_ptr = aiclass_idx_to_ptr(aiclass_idx);
        ai->pFrames = aiframe_idx_to_ptr(frame_idx);
        ai->pFleeFromThing = thing_idx_to_ptr(flee_idx);
        ai->pTargetThing = thing_idx_to_ptr(target_idx);
        ai->pGoalThing = thing_idx_to_ptr(goal_idx);
        for (int k = 0; k < 4; k++) {
            u32 tp = thing_idx_to_ptr(tx_idx[k]);
            memcpy((u8 *)ai + 0x2FC + k * 4, &tp, 4);
        }
        if (has_wpnt) {
            SithThing *wt = (SithThing *)heap_alloc(sizeof(SithThing), 0);
            if (!wt) return 0;
            mem_zero_dcache(wt, sizeof(SithThing));
            wt->pos = wpnt_pos;
            wt->inSector.pInSector = sector_idx_to_ptr(wpnt_sec);
            ai->pWpntThing = (s32)(u32)(uintptr_t)wt;
        } else {
            ai->pWpntThing = 0;
        }

        sithAI_apControlBlocks[slot] = (u32)(uintptr_t)ai;
        used_mask[slot] = 1;
        if (ai->pOwner) {
            SithThing *owner = (SithThing *)(uintptr_t)ai->pOwner;
            owner->pAIControl = (u32)(uintptr_t)ai;
        }
    }

    /* Rebuild AI free stack from unused slots */
    u16 top = 0;
    s16 hi = -1;
    for (int i = 149; i >= 0; i--) {
        if (!used_mask[i]) {
            sith_ai_table[top++] = (u8)i;
        } else if (i > hi) {
            hi = (s16)i;
        }
    }
    rs3d_byte_counter_h = top;
    sithAI_lastUsedAIIndex = (hi >= 0) ? hi : last_used;

    /* Awareness events */
    sithAIAwareness_numEvents = wr_f32(r);
    for (int i = 0; i < 32; i++) {
        if (!wr_bytes(r, &key_record_table_cell[i], sizeof(SithLoKeyRecord))) return 0;
        int32_t sec_idx = wr_s32(r);
        int32_t thg_idx = wr_s32(r);
        key_record_table_cell[i].transmitting_range_s32 = (s32)sector_idx_to_ptr(sec_idx);
        key_record_table_cell[i].thing = (s32)thing_idx_to_ptr(thg_idx);
    }

    /* Waypoints */
    wr_bytes(r, ai_waypoint_node_table_60, sizeof(ai_waypoint_node_table_60));
    wr_bytes(r, sithAIUtil_aWpntOwners, sizeof(sithAIUtil_aWpntOwners));
    sithAIUtil_activeWpntLayer = wr_u32(r);

    return !r->err;
}

static int read_chunk_ANIM(ws_rd_t *r)
{
    sithAnimate_FreeAllAnims();

    s16 saved_walk_prev = wr_s16(r);
    u16 saved_next_id   = wr_u16(r);
    int32_t pp_slot     = wr_s32(r);
    u16 active          = wr_u16(r);
    if (active > 48u) return 0;

    uint8_t used[48];
    memset(used, 0, sizeof(used));

    for (u16 n = 0; n < active; n++) {
        u8 slot = wr_u8(r);
        SithActiveAnimEntry ent;
        if (!wr_bytes(r, &ent, sizeof(ent))) return 0;
        int32_t sub_id       = wr_s32(r);
        int32_t thing_id     = wr_s32(r);
        int32_t prev_surf_id = wr_s32(r);
        int32_t ctrl_id      = wr_s32(r);
        if (slot >= 48u) return 0;

        u32 flg = (u32)ent.flags;
        if (flg & 0x04000000u) {
            ent.sub = cam_slot_idx_to_ptr(sub_id);
        } else if (flg & (0x40000000u | 0x10000000u | 0x08000000u | 0x00080000u | 0x00440000u)) {
            ent.sub = thing_idx_to_ptr(sub_id);
        } else if (flg & 0x00000030u) {
            ent.sub       = thing_idx_to_ptr(sub_id);
            ent.thing     = thing_idx_to_ptr(thing_id);
            ent.prev_surf = (s32)surface_idx_to_ptr(prev_surf_id);
        }
        if ((flg & 0x02400000u) && !(flg & 0x00040000u)) {
            ent.control_ptr_view.sith_player_control_block_ptr = sector_idx_to_ptr(ctrl_id);
        }

        sithAnimate_aAnims[slot] = ent;
        used[slot] = 1;

        /* Re-register material frame animations with atlas_ctx */
        if (flg & 0x00010000u) {
            void *holder = tex_inst_rec_ptr_by_entry_get(ent.control_ptr_view.h.task_register_u16);
            if (holder && ent.anim_rate > 0.0f) {
                anim_task_register(&sithAnimate_aAnims[slot], holder, ent.anim_rate, (s32)ent.cur);
            }
        }
    }

    /* Rebuild free stack */
    s16 top = 0;
    s16 hi = 0;
    for (int i = 47; i >= 0; i--) {
        if (!used[i]) {
            sith_animate_table[top++] = (s16)i;
        } else if (i + 1 > hi) {
            hi = (s16)(i + 1);
        }
    }
    anim_next_slot_index = top;
    walk_prev_idx_s = (hi > saved_walk_prev) ? hi : saved_walk_prev;
    anim_next_id_counter = saved_next_id;
    g_sithAnimate_pActivePushPullAnim = anim_slot_idx_to_ptr(pp_slot);

    return !r->err;
}

static int read_chunk_CAMS(ws_rd_t *r)
{
    int32_t active_cam = wr_s32(r);
    for (int i = 0; i < 8; i++) {
        u8 active_state[0x150];
        if (!wr_bytes(r, active_state, 0x150)) return 0;
        int32_t prim_idx    = wr_s32(r);
        int32_t sec_idx     = wr_s32(r);
        int32_t cam_sec_idx = wr_s32(r);
        int32_t cam_c8_idx  = wr_s32(r);

        memcpy(&camera_control_slot_table[i], active_state, 0x150);
        camera_control_slot_table[i].primary_focus_thing   = (s32)thing_idx_to_ptr(prim_idx);
        camera_control_slot_table[i].secondary_focus_thing = (s32)thing_idx_to_ptr(sec_idx);
        u32 psec = sector_idx_to_ptr(cam_sec_idx);
        u32 phdl = sector_idx_to_ptr(cam_c8_idx);
        memcpy((u8 *)&camera_control_slot_table[i] + 0x18, &psec, 4);
        memcpy((u8 *)&camera_control_slot_table[i] + 0xC8, &phdl, 4);
    }
    if (active_cam >= 0 && active_cam < 8)
        player_ctrl_ptr = cam_slot_idx_to_ptr(active_cam);

    wr_bytes(r, &sithCamera_camInfo, sizeof(SithLogoOrientBasis));
    sithCamera_pFollowAnchorSector = sector_idx_to_ptr(wr_s32(r));
    sithCamera_bCutsceneCamActive  = wr_u8(r);
    sithCamera_bCutsceneDisabled   = wr_u8(r);
    sithCamera_bLetterboxActive    = wr_u8(r);
    g_sithCamera_bUseRigCamera     = wr_u8(r);
    wr_bytes(r, &sithCamera_vecExtCameraOffset, sizeof(F5Vec3f));
    wr_bytes(r, &sithCamera_vecExtCameraLookOffset, sizeof(F5Vec3f));
    wr_bytes(r, &sithCamera_vecExtCameraPrevLookOffset, sizeof(F5Vec3f));
    wr_bytes(r, &sithCamera_vecFollowAnchor, sizeof(F5Vec3f));
    wr_bytes(r, &sithCamera_vecSmoothFocusPos, sizeof(F5Vec3f));
    wr_bytes(r, camera_cinematic_path_points_first, sizeof(camera_cinematic_path_points_first));
    sithCamera_numPathPoints       = wr_s32(r);
    sithCamera_bUnderwater         = wr_u8(r);
    sithCamera_bTargetLockActive   = wr_u8(r);
    sithCamera_bTargetLockMode     = wr_u8(r);
    sithCamera_followOffsetMode    = wr_s32(r);
    sithCamera_focusFadeAlpha      = wr_f32(r);
    g_sithCamera_focusZoomScale    = wr_f32(r);
    sithCamera_crawlStartDist      = wr_f32(r);
    sithCamera_recenterDelayTimer  = wr_f32(r);
    sithCamera_bRecenterPending    = wr_u8(r);
    return !r->err;
}

static int read_chunk_COGS(ws_rd_t *r)
{
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    wr_bytes(r, WS_COG_GLOBAL_REGS, 16u * sizeof(f32));
    g_sithCog_pUiControlCog     = cog_idx_to_ptr(wr_s32(r));
    cog_level_reset_gate_flag   = wr_u8(r);
    cog_last_dispatched_msg_type = wr_s8(r);
    mode_adv_timer_f            = wr_f32(r);

    u16 n_cogs = wr_u16(r);
    if (n_cogs != w->cog_count) return 0;

    const u16 *offs = (const u16 *)(uintptr_t)w->cog_offsets;
    for (u32 i = 0; i < n_cogs; i++) {
        u32 rec_va = w->cog_nodes + (u32)offs[i];
        u8 *rec = (u8 *)(uintptr_t)rec_va;

        u8  sym_count = wr_u8(r);
        u16 tile_id   = wr_u16(r);
        u16 cog_id    = wr_u16(r);
        u8  hdr[0x60];
        if (!wr_bytes(r, hdr, 0x60)) return 0;
        int32_t wa     = wr_s32(r);
        int32_t wb_val = wr_s32(r);
        u8 sval_mode   = wr_u8(r);
        int32_t cs_a[4];
        for (int f = 0; f < 4; f++) cs_a[f] = wr_s32(r);

        /* Sanity check against level's packed COG record */
        u16 live_tile = 0;
        memcpy(&live_tile, rec + 0x02, 2);
        if (rec[0x01] != sym_count || live_tile != tile_id)
            return 0;
        (void)cog_id;

        /* Decode top-level wait target */
        u8 st = hdr[0x05];
        u32 targ = 0; s32 sig = 0;
        decode_cog_wait(&st, wa, wb_val, &targ, &sig);
        hdr[0x05] = st;
        memcpy(hdr + 0x08, &targ, 4);
        memcpy(hdr + 0x0C, &sig,  4);

        /* Decode saved_stack_val pointer if mode 1 or 2 */
        u32 sym_vals_va = rec_va + 0x60u + (((u32)sym_count + 3u) & ~3u);
        if (sval_mode == 1) {
            u32 off = 0;
            memcpy(&off, hdr + 0x1C, 4);
            u32 ptr = sym_vals_va + off;
            memcpy(hdr + 0x1C, &ptr, 4);
        } else if (sval_mode == 2) {
            u32 ptr = WS_COG_ZERO_VEC_VA;
            memcpy(hdr + 0x1C, &ptr, 4);
        }

        /* Decode active callstack wait targets */
        u8 depth = hdr[0x10];
        if (depth > 4) depth = 4;
        for (int f = 0; f < depth; f++) {
            u32 w0 = 0;
            memcpy(&w0, hdr + 0x40 + f * 8, 4);
            u8 fst = (u8)((w0 >> 8) & 0xFFu);
            u32 ftarg = 0; s32 fsig = 0;
            decode_cog_wait(&fst, cs_a[f], 0, &ftarg, &fsig);
            w0 = (w0 & ~0x0000FF00u) | ((u32)fst << 8);
            memcpy(hdr + 0x40 + f * 8, &w0, 4);
            memcpy(hdr + 0x44 + f * 8, &ftarg, 4);
        }

        memcpy(rec, hdr, 0x60);
        if (sym_count > 0) {
            if (!wr_bytes(r, rec + 0x60, sym_count)) return 0;
            if (!wr_bytes(r, (void *)(uintptr_t)sym_vals_va, (size_t)sym_count * 4u)) return 0;
        }
    }

    return !r->err;
}

static int read_chunk_TIMR(ws_rd_t *r)
{
    delayed_timer_callback_entries[3].last_t = wr_u32(r);

    /* Clear pool + list cleanly (keep callback_entries[1..4] intact!) */
    mem_zero_dcache(g_delayed_timer_record_pool, sizeof(g_delayed_timer_record_pool));
    delayed_timer_free_stack_reset();
    sithEvent_pFirstQueuedEvent = 0;

    u16 cnt = wr_u16(r);
    if (cnt > 64u) return 0;
    for (u16 i = 0; i < cnt; i++) {
        u32 deadline = wr_u32(r);
        s32 ev_type  = wr_s32(r);
        u8 payload[0x10];
        if (!wr_bytes(r, payload, 0x10)) return 0;
        TimerRecord *rec = alloc_delayed_record_from_pool();
        if (rec) {
            rec->period = deadline;
            rec->last_t = ev_type;
            memcpy(rec->c_memcpy_u8, payload, 0x10);
            insert_record_sorted_by_key_into_head_list(rec);
        }
    }
    return !r->err;
}

/* Hydrate all chunks in strict dependency order:
 *   1. TIME + GSTA + INVT + WRLD
 *   2. THNG (rebuilds all things, sectors, attachments, puppets, swaps, shadows)
 *   3. SIAI + ANIM + CAMS + PLAY (all reference live things/puppets/sectors)
 *   4. COGS + TIMR (reference live things/puppets/tracks/anims/clock) */
static int worldsnap_hydrate_payload(const pc_worldsnap_hdr_t *hdr,
                                     const uint8_t *payload, size_t payload_len)
{
    /* Index all chunks by 4-char tag first so we can apply in dependency order */
    typedef struct { const uint8_t *data; uint32_t len; } chunk_ref_t;
    chunk_ref_t c_time = {0}, c_gsta = {0}, c_invt = {0}, c_play = {0};
    chunk_ref_t c_wrld = {0}, c_thng = {0}, c_siai = {0}, c_anim = {0};
    chunk_ref_t c_cams = {0}, c_cogs = {0}, c_timr = {0};

    ws_rd_t scan;
    wr_init(&scan, payload, payload_len);
    while (scan.pos < scan.len) {
        char tag[4];
        if (!wr_bytes(&scan, tag, 4)) return -1;
        uint32_t ver = wr_u32(&scan);
        uint32_t clen = wr_u32(&scan);
        (void)ver;
        if (scan.err || scan.pos + clen > scan.len) return -1;
        chunk_ref_t ref = { scan.data + scan.pos, clen };
        scan.pos += clen;

        if      (memcmp(tag, "TIME", 4) == 0) c_time = ref;
        else if (memcmp(tag, "GSTA", 4) == 0) c_gsta = ref;
        else if (memcmp(tag, "INVT", 4) == 0) c_invt = ref;
        else if (memcmp(tag, "PLAY", 4) == 0) c_play = ref;
        else if (memcmp(tag, "WRLD", 4) == 0) c_wrld = ref;
        else if (memcmp(tag, "THNG", 4) == 0) c_thng = ref;
        else if (memcmp(tag, "SIAI", 4) == 0) c_siai = ref;
        else if (memcmp(tag, "ANIM", 4) == 0) c_anim = ref;
        else if (memcmp(tag, "CAMS", 4) == 0) c_cams = ref;
        else if (memcmp(tag, "COGS", 4) == 0) c_cogs = ref;
        else if (memcmp(tag, "TIMR", 4) == 0) c_timr = ref;
    }

    if (!c_time.data || !c_wrld.data || !c_thng.data || !c_cogs.data) {
        fprintf(stderr, "[pc_worldsnap] missing required chunks\n");
        return -1;
    }

    /* Silence any startup SFX channels cleanly */
    for (int i = 0; i < 64; i++) {
        if (sithSound_aChannelSlots[i].chan_id != -1) {
            sithSoundMixer_FadeVolume(sithSound_aChannelSlots[i].chan_id, 0.0f, 0.0f);
        }
    }
    sithSound_pCurSectorMusicDesc = 0;
    sithSound_curSectorMusicChannel = -1;

    ws_rd_t r;
    #define APPLY_CHUNK(ref, fn, name) do { \
        if ((ref).data) { \
            wr_init(&r, (ref).data, (ref).len); \
            if (!(fn)(&r)) { \
                fprintf(stderr, "[pc_worldsnap] FAILED chunk %s (pos=%zu/%zu)\n", \
                        (name), r.pos, r.len); \
                return -1; \
            } \
        } \
    } while (0)

    APPLY_CHUNK(c_time, read_chunk_TIME, "TIME");
    APPLY_CHUNK(c_gsta, read_chunk_GSTA, "GSTA");
    APPLY_CHUNK(c_invt, read_chunk_INVT, "INVT");
    APPLY_CHUNK(c_wrld, read_chunk_WRLD, "WRLD");
    APPLY_CHUNK(c_thng, read_chunk_THNG, "THNG");
    APPLY_CHUNK(c_siai, read_chunk_SIAI, "SIAI");
    APPLY_CHUNK(c_anim, read_chunk_ANIM, "ANIM");
    APPLY_CHUNK(c_cams, read_chunk_CAMS, "CAMS");
    APPLY_CHUNK(c_play, read_chunk_PLAY, "PLAY");
    APPLY_CHUNK(c_cogs, read_chunk_COGS, "COGS");
    APPLY_CHUNK(c_timr, read_chunk_TIMR, "TIMR");
    #undef APPLY_CHUNK

    /* Refresh surface override tiles & stream PVS sectors around restored camera */
    WorldCtx *w = (WorldCtx *)(uintptr_t)world_ptr;
    WpCtx *wp = F5_PTR_GET(wp_ctx_ptr, WpCtx);
    if (w && w->slot_table) {
        SurfOverrideTable *ov = (SurfOverrideTable *)(uintptr_t)w->slot_table;
        for (u32 i = 0; i < ov->count && i < 64u; i++) {
            u32 sp = surface_idx_to_ptr((int32_t)ov->slots[i].surf_idx);
            if (sp) sithThing_RefreshSlotBitmapState((void *)(uintptr_t)sp);
        }
    }

    /* Refresh HUD C-button quick slots (Lighter/Whip/Revolver/etc.) now that
     * inventory and player state are hydrated. Without this, sithInventory_InitInventory
     * during level boot cleared slots 2..4 to 0 before snapshot hydration ran. */
    if (w && w->sprite_tex) {
        void *hud = (void *)(uintptr_t)w->sprite_tex;
        for (int i = 0; i < 3; i++) {
            u8 slot_item = g_hud_saved_quick_slots[i];
            if (slot_item != 0 &&
                (sithInventory_GetInventory(slot_item) == 0 ||
                 sithInventory_IsInventoryAvailable(slot_item) == 0)) {
                slot_item = 0;
            }
            hud_quick_slot_assign(hud, i + 2, slot_item, NULL, 1);
        }
        SithThing *player = NULL;
        if (cur_actor_ptr) {
            u32 pva = *(u32 *)(uintptr_t)cur_actor_ptr;
            if (pva) player = (SithThing *)(uintptr_t)pva;
        }
        if (player && player->curWeaponID > 0) {
            hud_quick_slot_dim_by_item(hud, (s32)player->curWeaponID);
        }
    }

    /* Reset UI/fade/loading gates so frame 1 triggers sector_tiles_load_new()
     * AFTER engine_task_kickoff_completion_release() starts the mesh worker,
     * while rectsup_gate_f pauses physics until tiles finish streaming and
     * tint_scale == 1.0f avoids a slow black fade-in. */
    scene_mode_progress_latch = SCENE_PAUSE_STATE_GAMEPLAY;
    scene_entry_timer_f = -1.0f;
    g_mode_progress_poll_timer = -1.0f;
    progress_gate_f = (sithCamera_bLetterboxActive != 0) ? 1.0f : 0.0f;
    screen_fade_rate_f = 0.0f;
    screen_fade_level = 0.0f;
    screen_fade_pos_f = 1.0f;
    sithCog_cutsceneSkipCountdown = 1;
    if (wp) {
        wp->tint_scale = 1.0f;
    }
    rectsup_gate_f = 0.001f;

    fprintf(stderr,
            "[pc_worldsnap] HYDRATED L%02u %s (t=%.1fs, HP=%u/%u, things=%u)\n",
            hdr->level_id, hdr->level_name,
            (double)hdr->game_time_ms / 1000.0, hdr->player_hp, hdr->player_max_hp,
            hdr->active_things);
    return 0;
}

/* =========================================================================
 * Thread-Safe Request State Machine & Engine Hooks
 * ========================================================================= */

enum {
    WS_STATE_IDLE = 0,
    WS_STATE_LOAD_PENDING = 1,
    WS_STATE_LOAD_HYDRATING = 2
};

static pthread_mutex_t g_ws_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_ws_in_gameplay = 0;

/* Pending save request (serviced at top of poll_mode_progress) */
static volatile int g_ws_save_pending = 0;
static int  g_ws_save_slot = -1;
static char g_ws_save_path[1024];

/* Pending load state (validated payload buffered in host RAM across reload) */
static volatile int g_ws_load_state = WS_STATE_IDLE;
static int                g_ws_load_slot = -1;
static char               g_ws_load_path[1024];
static pc_worldsnap_hdr_t g_ws_load_hdr;
static uint8_t           *g_ws_load_payload = NULL;
static size_t             g_ws_load_payload_len = 0;

int pc_worldsnap_in_gameplay(void)
{
    return g_ws_in_gameplay;
}

void pc_worldsnap_set_in_gameplay(int in_gameplay)
{
    g_ws_in_gameplay = in_gameplay ? 1 : 0;
}

int pc_worldsnap_load_pending(void)
{
    return g_ws_load_state == WS_STATE_LOAD_PENDING;
}

int pc_worldsnap_is_hydrating(void)
{
    return g_ws_load_state == WS_STATE_LOAD_HYDRATING;
}

int pc_worldsnap_request_save(const char *path, int slot, char *err_buf, size_t err_sz)
{
    if (!path || !path[0]) {
        if (err_buf) snprintf(err_buf, err_sz, "empty path");
        return -1;
    }
    if (!g_ws_in_gameplay) {
        if (err_buf) snprintf(err_buf, err_sz, "Quick-save requires active gameplay (load a level first)");
        return -1;
    }
    pthread_mutex_lock(&g_ws_mu);
    snprintf(g_ws_save_path, sizeof(g_ws_save_path), "%s", path);
    g_ws_save_slot = slot;
    g_ws_save_pending = 1;
    pthread_mutex_unlock(&g_ws_mu);
    return 0;
}

int pc_worldsnap_request_load(const char *path, int slot, char *err_buf, size_t err_sz)
{
    if (!path || !path[0]) {
        if (err_buf) snprintf(err_buf, err_sz, "empty path");
        return -1;
    }
#ifdef __DREAMCAST__
    FILE *f = dc_quicksave_open();
#else
    FILE *f = fopen(path, "rb");
#endif
    if (!f) {
        if (err_buf) snprintf(err_buf, err_sz, "not found");
        return -1;
    }
    pc_worldsnap_hdr_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "truncated header");
        return -1;
    }
    if (memcmp(hdr.magic, PC_WORLDSNAP_MAGIC, 8) != 0) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "not a world snapshot");
        return -1;
    }
    if (hdr.version != PC_WORLDSNAP_VERSION) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "unsupported snapshot version %u", hdr.version);
        return -1;
    }
    if (hdr.level_id >= 17u) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "invalid level id %u", hdr.level_id);
        return -1;
    }
    if (hdr.payload_len == 0 || hdr.payload_len > 16u * 1024u * 1024u) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "invalid payload size %u", hdr.payload_len);
        return -1;
    }
    uint8_t *payload = (uint8_t *)malloc(hdr.payload_len);
    if (!payload) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_sz, "out of memory");
        return -1;
    }
    if (fread(payload, 1, hdr.payload_len, f) != hdr.payload_len) {
        fclose(f);
        free(payload);
        if (err_buf) snprintf(err_buf, err_sz, "truncated payload");
        return -1;
    }
    fclose(f);

    if (ws_crc32(payload, hdr.payload_len) != hdr.payload_crc32) {
        free(payload);
        if (err_buf) snprintf(err_buf, err_sz, "CRC-32 mismatch (corrupted file)");
        return -1;
    }
    hdr.level_name[sizeof(hdr.level_name) - 1] = '\0';

    pthread_mutex_lock(&g_ws_mu);
    free(g_ws_load_payload);
    g_ws_load_payload = payload;
    g_ws_load_payload_len = hdr.payload_len;
    g_ws_load_hdr = hdr;
    g_ws_load_slot = slot;
    snprintf(g_ws_load_path, sizeof(g_ws_load_path), "%s", path);
    g_ws_load_state = WS_STATE_LOAD_PENDING;
    pthread_mutex_unlock(&g_ws_mu);
    return 0;
}

int pc_worldsnap_poll_frame(void *scene_ctx_ptr, void *boot_ctx_buf)
{
    /* 1. Service pending save at clean frame boundary */
    if (g_ws_save_pending) {
        char path[1024];
        int slot;
        pthread_mutex_lock(&g_ws_mu);
        snprintf(path, sizeof(path), "%s", g_ws_save_path);
        slot = g_ws_save_slot;
        g_ws_save_pending = 0;
        pthread_mutex_unlock(&g_ws_mu);

        char err[192] = "";
        pc_worldsnap_hdr_t hdr;
        int rc = worldsnap_capture_to_file(path, err, sizeof(err), &hdr);
        char msg[256];
        if (rc == 0) {
            uint32_t sec = hdr.game_time_ms / 1000u;
            if (slot >= 0)
                snprintf(msg, sizeof(msg), "Saved slot %d (%s · %u:%02u)",
                         slot, hdr.level_name, sec / 60u, sec % 60u);
            else
                snprintf(msg, sizeof(msg), "Saved snapshot (%s · %u:%02u)",
                         hdr.level_name, sec / 60u, sec % 60u);
            pc_savestate_post_result(0, msg);
        } else {
            snprintf(msg, sizeof(msg), "Save failed: %s", err);
            pc_savestate_post_result(1, msg);
        }
    }

    /* 2. Service pending load: trigger clean teardown + level reload */
    if (g_ws_load_state == WS_STATE_LOAD_PENDING) {
        pthread_mutex_lock(&g_ws_mu);
        uint32_t target_level = g_ws_load_hdr.level_id;
        g_ws_load_state = WS_STATE_LOAD_HYDRATING;
        pthread_mutex_unlock(&g_ws_mu);

        if (scene_mode_progress_latch == SCENE_PAUSE_STATE_IN_MENU && scene_ctx_ptr && boot_ctx_buf) {
            inv_menu_close(scene_ctx_ptr, boot_ctx_buf);
            scene_mode_progress_latch = SCENE_PAUSE_STATE_GAMEPLAY;
        }
        mode_cell_ptr = (s32)target_level;
        g_engine_game_state.mode_advance_flag = 0;
        if (scene_ctx_ptr) {
            ((Rs3dLoSceneStepCtx *)scene_ctx_ptr)->quit_flag = 1;
        }
        return 1; /* caller jumps to done: -> world_ctx_teardown_all() -> returns 1 -> immediate reload */
    }

    return 0;
}

int pc_worldsnap_prepare_boot_jump(int32_t *out_level_id)
{
    if (g_ws_load_state != WS_STATE_LOAD_PENDING)
        return 0;
    pthread_mutex_lock(&g_ws_mu);
    if (g_ws_load_state != WS_STATE_LOAD_PENDING) {
        pthread_mutex_unlock(&g_ws_mu);
        return 0;
    }
    if (out_level_id) *out_level_id = (int32_t)g_ws_load_hdr.level_id;
    g_ws_load_state = WS_STATE_LOAD_HYDRATING;
    pthread_mutex_unlock(&g_ws_mu);
    return 1;
}

int pc_worldsnap_on_level_boot(void)
{
    if (g_ws_load_state != WS_STATE_LOAD_HYDRATING)
        return 0;

    pthread_mutex_lock(&g_ws_mu);
    pc_worldsnap_hdr_t hdr = g_ws_load_hdr;
    uint8_t *payload = g_ws_load_payload;
    size_t payload_len = g_ws_load_payload_len;
    int slot = g_ws_load_slot;
    g_ws_load_payload = NULL;
    g_ws_load_payload_len = 0;
    g_ws_load_state = WS_STATE_IDLE;
    pthread_mutex_unlock(&g_ws_mu);

    int rc = -1;
    if (payload && payload_len > 0) {
        rc = worldsnap_hydrate_payload(&hdr, payload, payload_len);
    }
    free(payload);

    pc_savestate_notify_post_load();

    char msg[256];
    if (rc == 0) {
        uint32_t sec = hdr.game_time_ms / 1000u;
        if (slot >= 0)
            snprintf(msg, sizeof(msg), "Loaded slot %d (%s · %u:%02u)",
                     slot, hdr.level_name, sec / 60u, sec % 60u);
        else
            snprintf(msg, sizeof(msg), "Loaded snapshot (%s · %u:%02u)",
                     hdr.level_name, sec / 60u, sec % 60u);
        pc_savestate_post_result(0, msg);
        return 1;
    } else {
        snprintf(msg, sizeof(msg), "Snapshot load failed (level %u mismatch)", hdr.level_id);
        pc_savestate_post_result(1, msg);
        return 0;
    }
}
