#ifndef PS4_DBG_MENU_H
#define PS4_DBG_MENU_H

#ifdef __cplusplus
extern "C" {
#endif

/* Live PS4 dev menu toggles (open/close with L3+R3, L1/R1 page, D-Pad + X). */
extern volatile int g_ps4_dbg_open;
extern volatile int g_ps4_dbg_page;          /* 0: RENDER (live), 1: RADV/ACO (restart) */
extern volatile int g_ps4_dbg_cursor;

/* Page 0: live renderer toggles */
extern volatile int g_ps4_dbg_atest;         /* 0: ALPHA TEST */
extern volatile int g_ps4_dbg_akill;         /* 1: ALPHA KILL */
extern volatile int g_ps4_dbg_clip;          /* 2: CLIP DISCARD */
extern volatile int g_ps4_dbg_a0_mode;       /* 3: A=0 STATT KILL */
extern volatile int g_ps4_dbg_zwrite;        /* 4: DEPTH WRITE */
extern volatile int g_ps4_dbg_blend;         /* 5: ALPHA BLEND */
extern volatile int g_ps4_dbg_merge;         /* 6: DRAW MERGING */
extern volatile int g_ps4_dbg_flush_all;     /* 7: FLUSH DRAWS */
extern volatile int g_ps4_dbg_bc;            /* 8: NATIVE BC1/2/3 */
extern volatile int g_ps4_dbg_vraw;          /* 9: NATIVE VTX */
extern volatile int g_ps4_dbg_zc;            /* 10: ZERO COPY */
extern volatile int g_ps4_dbg_cas;           /* 11: CAS SCHAERFE */
extern volatile int g_ps4_dbg_pink;          /* 12: legacy (replaced by LOD) */
extern volatile int g_ps4_dbg_lod;           /* 12: SCENERY LOD (0=1.0, 1=0.6, 2=0.4) */
extern volatile int g_ps4_dbg_tex_gen;       /* Bumped when BC toggle changes */

extern volatile int g_ps4_dbg_stage_cache;
extern volatile int g_ps4_dbg_hash_5slice;
extern volatile int g_ps4_dbg_unaligned_vf;

#define PS4_DBG_ITEM_COUNT 13

/* Page 1: RADV/ACO startup flags saved to /data/takedawn/radv_cfg.txt */
extern volatile int g_ps4_radv_cfg[13];

void ps4_dbg_menu_init(void);
void ps4_dbg_menu_toggle(int idx);
int  ps4_dbg_menu_get(int idx);
const char *ps4_dbg_menu_label(int idx);
void ps4_dbg_radv_save(void);
void ps4_dbg_radv_load(void);

#ifdef __cplusplus
}
#endif

#endif /* PS4_DBG_MENU_H */
