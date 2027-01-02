/* SPDX-License-Identifier: AGPL-3.0-or-later */
/*
 * Local launcher-side task query, native haptic feedback, and multi-tier icon loader
 * for HyperOS 4 Rust launcher (com.miui.home).
 * Adapted from KonAyame774/hyperos-side-slide-prev-app (GPL-3.0).
 */
#define _GNU_SOURCE
#include "home_back_local_backend.h"

#include <android/log.h>
#include <ctype.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_TAG "HyperCeiler.BackLocal"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

#define ACTIVITY_TYPE_STANDARD 1
#define WINDOWING_MODE_PINNED 2
#define WINDOWING_MODE_FREEFORM 5
#define RECENT_IGNORE_UNAVAILABLE 2
#define BITMAP_CONFIG_ARGB_8888 5
#define BITMAP_DEFAULT_DENSITY 480
#define ICON_OUT_SIZE 96
#define ICON_CACHE_CAP 16
#define ICON_MAX_SRC_DIM 2048
#define ICON_MAX_FILE_BYTES (2u * 1024u * 1024u)
#define PAINT_STYLE_FILL 0
#define PAINT_STYLE_STROKE 1
#define MIUI_MOD_ICONS_DIR "/product/media/theme/miui_mod_icons"
#define MIUI_ACTIVE_THEME_ICONS_ZIP "/data/system/theme/icons"
#define MAX_VECTOR_PATHS 96
#define MAX_VECTOR_STACK 16
#define MAX_SHAPE_GRAD_STOPS 4
#define DRAWABLE_TYPE_BITMAP 0
#define DRAWABLE_TYPE_XML 1

/* ---------------- Verified ABI Structs ---------------- */

/* Rust &str / byte slice returned in (x0, x1) or referenced via pointer */
struct StrSlice {
    const char *ptr;
    size_t len;
};

struct ByteSlice {
    const uint8_t *ptr;
    size_t len;
};

/* Return struct of hyper_foundation::resources_util::get_resources */
struct GetResourcesRet {
    uint64_t is_err;
    void *val;
};

/* GestureBackArrowView::calculate_positions output (16 bytes) */
struct ArrowPositions {
    float bg_left;
    float bg_right;
    float arrow_left;
    float arrow_right;
};
_Static_assert(sizeof(struct ArrowPositions) == 16, "ArrowPositions size mismatch");

/* ArrowProxy::draw animation parameter (reads +0x08, +0x0C, +0x10) */
struct ArrowAnimArg {
    uint8_t opaque[8];
    float center_y;
    float arrow_scale;
    int32_t alpha;
};
_Static_assert(offsetof(struct ArrowAnimArg, center_y) == 0x08, "center_y offset mismatch");
_Static_assert(offsetof(struct ArrowAnimArg, arrow_scale) == 0x0C, "arrow_scale offset mismatch");
_Static_assert(offsetof(struct ArrowAnimArg, alpha) == 0x10, "alpha offset mismatch");

/* Internal rustc RawVec/String layout in libapp_launcher.so (24 bytes) */
struct RustString {
    size_t cap;
    uint8_t *ptr;
    size_t len;
};
_Static_assert(sizeof(struct RustString) == 24, "RustString size mismatch");
_Static_assert(offsetof(struct RustString, ptr) == 8, "RustString ptr offset mismatch");
_Static_assert(offsetof(struct RustString, len) == 16, "RustString len offset mismatch");

/* abi_stable::std_types::RString / RVec<u8> (32 bytes) */
struct RString {
    const uint8_t *data;
    size_t len;
    size_t cap;
    const void *vtable;
};
_Static_assert(sizeof(struct RString) == 32, "RString size mismatch");

/* abi_stable::std_types::RVec<*mut T> (32 bytes) */
struct RVecPtr {
    void **data;
    size_t len;
    size_t cap;
    const void *vtable;
};
_Static_assert(sizeof(struct RVecPtr) == 32, "RVecPtr size mismatch");

/* abi_stable::RResult<i32, RString> (40 bytes) */
struct RResI32 {
    uint8_t tag;
    uint8_t pad[3];
    int32_t val;
    uint8_t rest[32];
};
_Static_assert(sizeof(struct RResI32) == 40, "RResI32 size mismatch");
_Static_assert(offsetof(struct RResI32, val) == 4, "RResI32 val offset mismatch");

/* abi_stable::RResult<u32, RString> (40 bytes) */
struct RResU32 {
    uint8_t tag;
    uint8_t pad[3];
    uint32_t val;
    uint8_t rest[32];
};
_Static_assert(sizeof(struct RResU32) == 40, "RResU32 size mismatch");
_Static_assert(offsetof(struct RResU32, val) == 4, "RResU32 val offset mismatch");

/* abi_stable::RResult<RString, RString> (40 bytes) */
struct RResRStr {
    uint8_t tag;
    uint8_t pad[7];
    struct RString str;
};
_Static_assert(sizeof(struct RResRStr) == 40, "RResRStr size mismatch");
_Static_assert(offsetof(struct RResRStr, str) == 8, "RResRStr str offset mismatch");

/* abi_stable::RResult<(), RString> (40 bytes) */
struct RResEmpty {
    uint8_t tag;
    uint8_t pad[7];
    struct RString err;
};
_Static_assert(sizeof(struct RResEmpty) == 40, "RResEmpty size mismatch");
_Static_assert(offsetof(struct RResEmpty, err) == 8, "RResEmpty err offset mismatch");

/* abi_stable::RResult<*mut T, RString> (40 bytes) */
struct RResPtr {
    uint8_t tag;
    uint8_t pad[7];
    union {
        void *ptr;
        struct RString err;
    } u;
};
_Static_assert(sizeof(struct RResPtr) == 40, "RResPtr size mismatch");
_Static_assert(offsetof(struct RResPtr, u) == 8, "RResPtr union offset mismatch");

/* abi_stable::RResult<*mut ApplicationInfo, HyperError> (48 bytes) */
struct RResPmAppInfo {
    uint8_t tag;
    uint8_t pad[7];
    union {
        void *ptr;
        struct {
            int64_t code;
            struct RString msg;
        } err;
    } u;
};
_Static_assert(sizeof(struct RResPmAppInfo) == 48, "RResPmAppInfo size mismatch");
_Static_assert(offsetof(struct RResPmAppInfo, u) == 8, "RResPmAppInfo union offset mismatch");

/* abi_stable::RResult<RVec<*mut T>, RString> (40 bytes) */
struct RResRVecPtr {
    uint8_t tag;
    uint8_t pad[7];
    union {
        struct RVecPtr vec;
        struct RString err;
    } u;
};
_Static_assert(sizeof(struct RResRVecPtr) == 40, "RResRVecPtr size mismatch");
_Static_assert(offsetof(struct RResRVecPtr, u) == 8, "RResRVecPtr union offset mismatch");

/* abi_stable::ROption<RString> (40 bytes) */
struct ROptRStr {
    uint8_t tag; /* 0 = RSome, 1 = RNone */
    uint8_t pad[7];
    struct RString str;
};
_Static_assert(sizeof(struct ROptRStr) == 40, "ROptRStr size mismatch");
_Static_assert(offsetof(struct ROptRStr, str) == 8, "ROptRStr str offset mismatch");

/* abi_stable::std_types::RVec<RString> (32 bytes) */
struct RVecRStr {
    struct RString *data;
    size_t len;
    size_t cap;
    const void *vtable;
};
_Static_assert(sizeof(struct RVecRStr) == 32, "RVecRStr size mismatch");

/* abi_stable::ROption<RVec<RString>> (40 bytes) */
struct ROptRVecRStr {
    uint8_t tag; /* 0 = RSome, 1 = RNone */
    uint8_t pad[7];
    struct RVecRStr vec;
};
_Static_assert(sizeof(struct ROptRVecRStr) == 40, "ROptRVecRStr size mismatch");
_Static_assert(offsetof(struct ROptRVecRStr, vec) == 8, "ROptRVecRStr vec offset mismatch");

/* abi_stable::RResult<ROption<RString>, RString> (48 bytes) */
struct RResOptRStr {
    uint8_t outer_tag; /* 0 = ROk, 1 = RErr */
    uint8_t pad0[7];
    uint8_t opt_tag;   /* 0 = RSome, 1 = RNone */
    uint8_t pad1[7];
    struct RString str;
};
_Static_assert(sizeof(struct RResOptRStr) == 48, "RResOptRStr size mismatch");
_Static_assert(offsetof(struct RResOptRStr, opt_tag) == 8, "RResOptRStr opt_tag offset mismatch");
_Static_assert(offsetof(struct RResOptRStr, str) == 16, "RResOptRStr str offset mismatch");

struct RVecTypeId {
    uint64_t a;
    uint64_t b;
    uint64_t c;
};
_Static_assert(sizeof(struct RVecTypeId) == 24, "RVecTypeId size mismatch");

typedef void (*fn_rvec_drop_t)(void *rvec);

static inline void drop_rvec_like(void *obj, const void *vtable) {
    if (vtable != NULL) {
        const void *const *vt = (const void *const *)vtable;
        if (vt[3] != NULL) {
            ((fn_rvec_drop_t)vt[3])(obj);
        }
    }
}

static struct RVecTypeId synth_rvec_type_id(void) {
    struct RVecTypeId id = {0, 0, 0};
    return id;
}

static void synth_rvec_drop(void *p) {
    (void)p;
}

static const void *const kSynthRVecVTable[8] = {
    NULL,
    NULL,
    (const void *)synth_rvec_type_id,
    (const void *)synth_rvec_drop,
    NULL,
    NULL,
    NULL,
    NULL,
};

static struct RString make_synth_rstring(const char *s) {
    struct RString out;
    out.data = (const uint8_t *)s;
    out.len = strlen(s);
    out.cap = out.len;
    out.vtable = kSynthRVecVTable;
    return out;
}

static struct RResI32 make_rres_i32_ok(int32_t v) {
    struct RResI32 r;
    memset(&r, 0, sizeof(r));
    r.tag = 0;
    r.val = v;
    return r;
}

static struct RResU32 make_rres_u32_ok(uint32_t v) {
    struct RResU32 r;
    memset(&r, 0, sizeof(r));
    r.tag = 0;
    r.val = v;
    return r;
}

static struct RResRStr make_rres_rstr_ok(const char *s) {
    struct RResRStr r;
    memset(&r, 0, sizeof(r));
    r.tag = 0;
    r.str = make_synth_rstring(s);
    return r;
}

static struct RResOptRStr make_rres_opt_rstr_some(const char *s) {
    struct RResOptRStr r;
    memset(&r, 0, sizeof(r));
    r.outer_tag = 0;
    r.opt_tag = 0;
    r.str = make_synth_rstring(s);
    return r;
}

static struct RResOptRStr make_rres_opt_rstr_none(void) {
    struct RResOptRStr r;
    memset(&r, 0, sizeof(r));
    r.outer_tag = 0;
    r.opt_tag = 1;
    return r;
}

/* ---------------- Function Pointer Typedefs ---------------- */

typedef void *(*fn_dlopen_t)(const char *filename, int flags);

typedef void (*fn_load_app_config_t)(void *sret,
                                     struct RustString *pkg,
                                     struct RustString *target_entities);

typedef struct RResI32 (*fn_AXMLParser_i32_t)(void *parser);
typedef struct RResOptRStr (*fn_AXMLParser_get_name_t)(void *parser);
typedef struct RResOptRStr (*fn_AXMLParser_get_attr_str_t)(void *parser, int32_t idx);

typedef struct RResU32 (*fn_Resources_get_identifier_t)(void *res,
                                                        struct RString *name,
                                                        struct RString *def_type);
typedef struct RResU32 (*fn_Resources_get_identifier_with_pkg_t)(void *res,
                                                                 const char *name_ptr,
                                                                 size_t name_len,
                                                                 const char *type_ptr,
                                                                 size_t type_len,
                                                                 const char *pkg_ptr,
                                                                 size_t pkg_len);
typedef struct RResRStr (*fn_Resources_get_text_t)(void *res, uint32_t res_id);

typedef void *(*fn_content_resolver_new_t)(void *runtime_ctx);
typedef struct RResRStr (*fn_settings_global_get_string_t)(void *cr,
                                                           const char *key,
                                                           size_t key_len);
typedef uint64_t (*fn_Bundle_get_i32_t)(void *bundle, const char *key_ptr, size_t key_len);
typedef uint8_t (*fn_Bundle_contains_key_t)(void *bundle, const char *key_ptr, size_t key_len);
typedef uint8_t (*fn_read_from_settings_t)(void);
typedef uint8_t (*fn_start_voice_service_t)(const char *func_ptr,
                                            size_t func_len,
                                            const char *sess_ptr,
                                            size_t sess_len,
                                            const char *action_ptr,
                                            size_t action_len);
typedef void (*fn_pause_reset_t)(void *self);

typedef void (*fn_haptic_ext_t)(void *runtime_ctx, int32_t effect_id);

/* Task & Scene switching C-ABIs */
typedef struct RResRVecPtr (*fn_Task_get_running_tasks_t)(int32_t max_num);
typedef struct RResRVecPtr (*fn_Task_get_tasks_t)(int32_t max_num,
                                                   uint8_t filter_only_visible_recents,
                                                   uint8_t keep_intent_extra,
                                                   int32_t display_id);
typedef struct RResRVecPtr (*fn_Task_get_recent_tasks_t)(int32_t max_num, int32_t flags);
typedef int32_t (*fn_TaskInfo_get_i32_t)(const void *info);
typedef const void *(*fn_TaskInfo_get_ptr_t)(const void *info);
typedef void *(*fn_Bundle_default_t)(void);
typedef void (*fn_Bundle_drop_t)(void *bundle);
typedef struct RResI32 (*fn_Scene_start_activity_from_recents_t)(int32_t task_id, void *bundle);

/* Graphics C-ABIs */
typedef void *(*fn_RustPaint_init_t)(void);
typedef void (*fn_RustPaint_drop_t)(void *paint);
typedef void (*fn_RustPaint_set_alpha_t)(void *paint, int32_t alpha);
typedef void (*fn_RustPaint_set_color_t)(void *paint, uint32_t argb);
typedef struct RResEmpty (*fn_RustPaint_set_style_t)(void *paint, uint8_t style);
typedef void (*fn_RustPaint_set_stroke_width_t)(void *paint, float width);
typedef void (*fn_RustPaint_set_bool_t)(void *paint, uint8_t val);

typedef void *(*fn_Path_new_t)(void);
typedef void (*fn_Path_drop_t)(void *path);
typedef void (*fn_Path_reset_t)(void *path);
typedef void (*fn_Path_xy_t)(void *path, float x, float y);
typedef void (*fn_Path_quad_to_t)(void *path, float x1, float y1, float x2, float y2);
typedef void (*fn_Path_cubic_to_t)(void *path,
                                   float x1,
                                   float y1,
                                   float x2,
                                   float y2,
                                   float x3,
                                   float y3);
typedef void (*fn_Path_close_t)(void *path);

typedef void *(*fn_RustCanvas_init_raster_t)(void *mutable_bmp);
typedef void (*fn_RustCanvas_drop_t)(void *canvas);
typedef void (*fn_RustCanvas_draw_path_t)(void *canvas, void *path, void *paint);
typedef void (*fn_RustCanvas_draw_round_rect_t)(void *canvas,
                                                void *paint,
                                                float left,
                                                float top,
                                                float right,
                                                float bottom,
                                                float rx,
                                                float ry);
typedef void (*fn_RustCanvas_draw_bitmap_rect_t)(void *canvas,
                                                 void *bitmap,
                                                 void *paint,
                                                 float src_l,
                                                 float src_t,
                                                 float src_r,
                                                 float src_b,
                                                 float dst_l,
                                                 float dst_t,
                                                 float dst_r,
                                                 float dst_b);

typedef void *(*fn_BitmapFactory_Options_new_t)(void);
typedef void (*fn_BitmapFactory_Options_destruct_t)(void *opts);
typedef void (*fn_BitmapFactory_Options_set_i32_t)(void *opts, int32_t val);
typedef void (*fn_BitmapFactory_Options_set_bool_t)(void *opts, uint8_t val);
typedef void *(*fn_bitmap_factory_decode_byte_array_reuse_t)(const uint8_t *data,
                                                             size_t len,
                                                             void *opts,
                                                             void *reuse);
typedef void *(*fn_BitmapFactory_Result_get_bitmap_t)(void *res);
typedef void (*fn_BitmapFactory_Result_destruct_t)(void *res);

typedef struct RResPtr (*fn_RustBitmap_create_t)(int32_t w,
                                                 int32_t h,
                                                 int32_t config,
                                                 int32_t density,
                                                 uint8_t has_alpha);
typedef struct RResPtr (*fn_RustBitmap_copy_t)(const void *bmp, int32_t config, uint8_t is_mutable);
typedef int32_t (*fn_RustBitmap_get_i32_t)(const void *bmp);
typedef uint8_t (*fn_RustBitmap_get_bool_t)(const void *bmp);
typedef void (*fn_RustBitmap_set_bool_t)(void *bmp, uint8_t val);
typedef void (*fn_RustBitmap_copyPixelsToBuffer_t)(const void *bmp, void *dst);
typedef void (*fn_RustBitmap_copyPixelsFromBuffer_t)(void *bmp, const void *src);
typedef void (*fn_RustBitmap_destruct_t)(void *bmp);

/* Schema / Bundle / Resources / TaskInfo C-ABIs */
typedef struct StrSlice (*fn_ComponentName_get_str_t)(const void *cn);
typedef uint32_t (*fn_Info_get_u32_t)(const void *info);
typedef void (*fn_Ptr_drop_t)(void *ptr);

typedef struct RResPmAppInfo (*fn_PackageManager_get_application_info_t)(const char *pkg,
                                                                         size_t pkg_len,
                                                                         uint64_t flags);
typedef struct ROptRStr (*fn_ApplicationInfo_get_sourceDir_t)(const void *ai);
typedef struct ROptRVecRStr (*fn_ApplicationInfo_get_splitSourceDirs_t)(const void *ai);
typedef struct RResPtr (*fn_Resources_load_drawable_t)(void *res, uint32_t res_id);
typedef struct RResPtr (*fn_Resources_get_drawable_for_density_t)(void *res,
                                                                  uint32_t res_id,
                                                                  uint32_t density);
typedef struct RResU32 (*fn_Resources_get_color_t)(void *res, uint32_t res_id, void *theme);
typedef struct RResPtr (*fn_Resources_get_csl_t)(void *res, uint32_t res_id, void *theme);
typedef uint32_t (*fn_ColorStateList_get_default_color_t)(const void *csl);
typedef void *(*fn_Resources_get_config_t)(void *res);
typedef struct RResPtr (*fn_Resources_get_metrics_t)(void *res);
typedef struct RResPtr (*fn_Resources_with_config_t)(void *am, void *cfg, void *metrics);
typedef void *(*fn_SafeOwnedAssetManager_new_t)(void);
typedef uint8_t (*fn_SafeOwnedAssetManager_add_asset_path_t)(void *am,
                                                             const char *path,
                                                             size_t len);
typedef void (*fn_SafeOwnedAssetManager_delete_t)(void *am);
typedef const struct ByteSlice *(*fn_Drawable_get_data_t)(const void *d);
typedef uint8_t (*fn_Drawable_get_bool_t)(const void *d);
typedef uint64_t (*fn_Drawable_color_value_t)(const void *d);

/* Internal libapp_launcher.so hook & helper typedefs */
typedef void (*fn_on_swipe_start_t)(void *self, const float *xy, uint8_t side);
typedef void (*fn_on_swipe_process_t)(void *self,
                                      uint8_t is_ready,
                                      uint8_t side,
                                      float offset_x,
                                      float raw_x,
                                      float raw_y);
typedef void (*fn_calculate_positions_t)(struct ArrowPositions *out,
                                         const void *arrow_view,
                                         const void *anim_state,
                                         float bg_width,
                                         float arrow_width);
typedef void (*fn_arrow_proxy_draw_t)(void *self,
                                      void *arrow_view,
                                      void *canvas,
                                      const struct ArrowPositions *pos,
                                      const struct ArrowAnimArg *anim);
typedef struct GetResourcesRet (*fn_get_resources_t)(const char *pkg, size_t pkg_len);


/* ---------------- Global State ---------------- */

static pthread_mutex_t g_icon_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic(void *) g_get_resources_atomic = NULL;
static fn_get_resources_t g_get_resources_fn = NULL;

struct LocalIconCacheEntry {
    char pkg[128];
    uint8_t rgba[ICON_OUT_SIZE * ICON_OUT_SIZE * 4];
    bool has_icon;
    uint32_t fallback_color;
    uint64_t lru_tick;
    bool valid;
};
static struct LocalIconCacheEntry g_icon_cache[ICON_CACHE_CAP];
static uint64_t g_icon_lru_clock = 0;


struct TaskApis {
    bool initialized;
    bool ready;
    fn_haptic_ext_t haptic_ext;
    fn_Task_get_running_tasks_t get_running_tasks;
    fn_Task_get_tasks_t get_tasks;
    fn_Task_get_recent_tasks_t get_recent_tasks;
    fn_TaskInfo_get_i32_t running_get_task_id;
    fn_TaskInfo_get_i32_t running_get_top_activity_type;
    fn_TaskInfo_get_i32_t running_get_display_id;
    fn_TaskInfo_get_i32_t recent_get_task_id;
    fn_TaskInfo_get_i32_t recent_get_top_activity_type;
    fn_TaskInfo_get_i32_t recent_get_display_id;
    fn_TaskInfo_get_ptr_t recent_get_configuration;
    fn_TaskInfo_get_ptr_t cfg_get_window_config;
    fn_TaskInfo_get_i32_t wcfg_get_windowing_mode;
    fn_Bundle_default_t bundle_default;
    fn_Bundle_drop_t bundle_drop;
    fn_Scene_start_activity_from_recents_t start_activity_from_recents;
};

struct IconApis {
    bool initialized;
    bool render_ready;
    bool decode_ready;
    bool tier3_ready;
    bool canvas_raster_ready;
    bool split_res_ready;
    /* Graphics */
    fn_RustPaint_init_t paint_init;
    fn_RustPaint_drop_t paint_drop;
    fn_RustPaint_set_alpha_t paint_set_alpha;
    fn_RustPaint_set_color_t paint_set_color;
    fn_RustPaint_set_style_t paint_set_style;
    fn_RustPaint_set_stroke_width_t paint_set_stroke_width;
    fn_RustPaint_set_bool_t paint_set_anti_alias;
    fn_RustPaint_set_bool_t paint_set_filter_bitmap;
    fn_RustPaint_set_bool_t paint_set_dither;
    fn_Path_new_t path_new;
    fn_Path_drop_t path_drop;
    fn_Path_reset_t path_reset;
    fn_Path_xy_t path_move_to;
    fn_Path_xy_t path_line_to;
    fn_Path_quad_to_t path_quad_to;
    fn_Path_cubic_to_t path_cubic_to;
    fn_Path_close_t path_close;
    fn_RustCanvas_init_raster_t canvas_init_raster;
    fn_RustCanvas_drop_t canvas_drop;
    fn_RustCanvas_draw_path_t canvas_draw_path;
    fn_RustCanvas_draw_round_rect_t canvas_draw_round_rect;
    fn_RustCanvas_draw_bitmap_rect_t canvas_draw_bitmap_rect;
    fn_BitmapFactory_Options_new_t bf_opts_new;
    fn_BitmapFactory_Options_destruct_t bf_opts_destruct;
    fn_BitmapFactory_Options_set_i32_t bf_opts_set_cfg;
    fn_BitmapFactory_Options_set_bool_t bf_opts_set_premul;
    fn_bitmap_factory_decode_byte_array_reuse_t bf_decode_bytes;
    fn_BitmapFactory_Result_get_bitmap_t bf_res_get_bmp;
    fn_BitmapFactory_Result_destruct_t bf_res_destruct;
    fn_RustBitmap_create_t bmp_create;
    fn_RustBitmap_copy_t bmp_copy;
    fn_RustBitmap_get_i32_t bmp_get_w;
    fn_RustBitmap_get_i32_t bmp_get_h;
    fn_RustBitmap_get_i32_t bmp_get_row_bytes;
    fn_RustBitmap_get_i32_t bmp_config;
    fn_RustBitmap_get_bool_t bmp_is_recycled;
    fn_RustBitmap_get_bool_t bmp_is_premul;
    fn_RustBitmap_set_bool_t bmp_set_premul;
    fn_RustBitmap_set_bool_t bmp_set_has_alpha;
    fn_RustBitmap_copyPixelsToBuffer_t bmp_copy_to_buf;
    fn_RustBitmap_copyPixelsFromBuffer_t bmp_copy_from_buf;
    /* Schema */
    fn_RustBitmap_destruct_t bmp_destruct;
    fn_ComponentName_get_str_t cn_get_pkg;
    fn_ComponentName_get_str_t cn_get_cls;
    fn_TaskInfo_get_ptr_t intent_get_component;
    fn_Info_get_u32_t act_get_icon_res;
    fn_Info_get_u32_t app_get_icon_res;
    fn_Info_get_u32_t app_get_round_icon_res;
    fn_ApplicationInfo_get_sourceDir_t app_get_source_dir;
    fn_ApplicationInfo_get_splitSourceDirs_t app_get_split_source_dirs;
    fn_Ptr_drop_t app_drop;
    /* UI */
    fn_TaskInfo_get_ptr_t recent_get_base_activity;
    fn_TaskInfo_get_ptr_t recent_get_top_activity;
    fn_TaskInfo_get_ptr_t recent_get_base_intent;
    fn_TaskInfo_get_ptr_t recent_get_top_activity_info;
    fn_TaskInfo_get_ptr_t recent_get_task_desc;
    fn_TaskInfo_get_ptr_t td_get_in_memory_icon;
    /* Bundle */
    fn_PackageManager_get_application_info_t pm_get_app_info;
    /* Foundation (direct unhooked exports) */
    fn_SafeOwnedAssetManager_new_t am_new;
    fn_SafeOwnedAssetManager_add_asset_path_t am_add_path;
    fn_SafeOwnedAssetManager_delete_t am_delete;
    /* Resources (direct unhooked exports) */
    fn_Resources_load_drawable_t res_load_drawable;
    fn_Resources_get_drawable_for_density_t res_get_drawable_for_density;
    fn_Resources_get_color_t res_get_color;
    fn_Resources_get_csl_t res_get_csl;
    fn_ColorStateList_get_default_color_t csl_get_default_color;
    fn_Ptr_drop_t csl_drop;
    fn_Resources_get_config_t res_get_config;
    fn_Resources_get_metrics_t res_get_metrics;
    fn_Resources_with_config_t res_with_config;
    fn_Ptr_drop_t res_drop;
    fn_Ptr_drop_t drawable_drop;
    fn_Drawable_get_data_t drawable_get_data;
    fn_Drawable_get_bool_t drawable_is_color;
    fn_Drawable_color_value_t drawable_color_value;
    fn_Drawable_get_bool_t drawable_is_empty;
};

static pthread_mutex_t g_api_lock = PTHREAD_MUTEX_INITIALIZER;
static struct TaskApis g_task_apis = {0};
static struct IconApis g_icon_apis = {0};

/* ---------------- Helpers ---------------- */

static inline float my_fabsf(float x) {
    return x < 0.0f ? -x : x;
}

static inline float my_clampf(float v, float lo, float hi) {
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static inline float my_sqrtf(float x) {
    if (x <= 0.0f) {
        return 0.0f;
    }
    float g = x;
    if (g < 1.0f) {
        g = 1.0f;
    }
    for (int i = 0; i < 6; i++) {
        g = 0.5f * (g + x / g);
    }
    return g;
}

#define MY_PI 3.14159265358979323846
#define MY_HALF_PI 1.57079632679489661923
#define MY_TWO_PI 6.28318530717958647692

static float my_sinf(float x) {
    double xd = (double)x;
    if (xd > MY_PI || xd < -MY_PI) {
        double turns = xd / MY_TWO_PI;
        long long k = (long long)(turns >= 0.0 ? turns + 0.5 : turns - 0.5);
        xd -= (double)k * MY_TWO_PI;
    }
    if (xd > MY_HALF_PI) {
        xd = MY_PI - xd;
    } else if (xd < -MY_HALF_PI) {
        xd = -MY_PI - xd;
    }
    float s = (float)xd;
    float s2 = s * s;
    return s * (1.0f + s2 * (-1.0f / 6.0f +
                            s2 * (1.0f / 120.0f +
                                  s2 * (-1.0f / 5040.0f +
                                        s2 * (1.0f / 362880.0f)))));
}

static float my_cosf(float x) {
    return my_sinf((float)((double)x + MY_HALF_PI));
}

static float my_atan_unit(float z) {
    float z2 = z * z;
    return z * (0.9998660f +
                z2 * (-0.3302995f +
                      z2 * (0.1801410f +
                            z2 * (-0.0851330f +
                                  z2 * 0.0208351f))));
}

static float my_atan2f(float y, float x) {
    float ax = my_fabsf(x);
    float ay = my_fabsf(y);
    if (ax == 0.0f && ay == 0.0f) {
        return 0.0f;
    }
    float a;
    if (ax >= ay) {
        a = my_atan_unit(ay / ax);
    } else {
        a = (float)MY_HALF_PI - my_atan_unit(ax / ay);
    }
    if (x < 0.0f) {
        a = (float)MY_PI - a;
    }
    if (y < 0.0f) {
        a = -a;
    }
    return a;
}

static float my_acosf(float x) {
    x = my_clampf(x, -1.0f, 1.0f);
    return my_atan2f(my_sqrtf(1.0f - x * x), x);
}

static inline float my_ease_out_cubic(float p) {
    float inv = 1.0f - my_clampf(p, 0.0f, 1.0f);
    return 1.0f - inv * inv * inv;
}


static void *resolve_public_sym(const char *lib_path, const char *sym_name) {
    void *sym = dlsym(RTLD_DEFAULT, sym_name);
    if (sym != NULL) {
        return sym;
    }
    if (lib_path != NULL) {
        void *handle = dlopen(lib_path, RTLD_NOW | RTLD_NOLOAD);
        if (handle == NULL) {
            handle = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
        }
        if (handle != NULL) {
            sym = dlsym(handle, sym_name);
        }
    }
    return sym;
}

static void *resolve_direct_lib_sym(const char *lib_path, const char *sym_name) {
    return resolve_public_sym(lib_path, sym_name);
}

static void ensure_task_apis(void) {
    pthread_mutex_lock(&g_api_lock);
    if (g_task_apis.initialized) {
        pthread_mutex_unlock(&g_api_lock);
        return;
    }
    g_task_apis.initialized = true;

    const char *ui_lib = "/system_ext/lib64/libhyper_os_ui_public.so";
    const char *app_lib = "/system_ext/lib64/libhyper_os_app_public.so";
    const char *schema_lib = "/system_ext/lib64/libhyper_os_schema_public.so";
    const char *bg_lib = "/system_ext/lib64/libhyper_os_background_tasks_public.so";

    g_task_apis.haptic_ext =
        (fn_haptic_ext_t)resolve_public_sym(bg_lib, "HapticFeedback_perform_ext_haptic_feedback");

    g_task_apis.get_running_tasks =
        (fn_Task_get_running_tasks_t)resolve_public_sym(ui_lib, "Task_get_running_tasks");
    g_task_apis.get_tasks = (fn_Task_get_tasks_t)resolve_public_sym(ui_lib, "Task_get_tasks");
    g_task_apis.get_recent_tasks =
        (fn_Task_get_recent_tasks_t)resolve_public_sym(ui_lib, "Task_get_recent_tasks");

    g_task_apis.running_get_task_id =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(ui_lib, "RunningTaskInfo_get_task_id");
    g_task_apis.running_get_top_activity_type =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(ui_lib, "RunningTaskInfo_get_top_activity_type");
    g_task_apis.running_get_display_id =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(ui_lib, "RunningTaskInfo_get_display_id");

    g_task_apis.recent_get_task_id =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_task_id");
    g_task_apis.recent_get_top_activity_type =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_top_activity_type");
    g_task_apis.recent_get_display_id =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_display_id");
    g_task_apis.recent_get_configuration =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_configuration");

    g_task_apis.cfg_get_window_config =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(app_lib, "Configuration_get_window_config");
    g_task_apis.wcfg_get_windowing_mode =
        (fn_TaskInfo_get_i32_t)resolve_public_sym(app_lib, "WindowConfiguration_get_windowing_mode");

    g_task_apis.bundle_default =
        (fn_Bundle_default_t)resolve_public_sym(schema_lib, "Bundle_default");
    g_task_apis.bundle_drop = (fn_Bundle_drop_t)resolve_public_sym(schema_lib, "Bundle_drop");

    g_task_apis.start_activity_from_recents =
        (fn_Scene_start_activity_from_recents_t)resolve_public_sym(
            ui_lib, "Scene_start_activity_from_recents");

    g_task_apis.ready =
        (g_task_apis.get_running_tasks != NULL || g_task_apis.get_tasks != NULL) &&
        g_task_apis.get_recent_tasks != NULL &&
        g_task_apis.running_get_task_id != NULL &&
        g_task_apis.running_get_top_activity_type != NULL &&
        g_task_apis.running_get_display_id != NULL &&
        g_task_apis.recent_get_task_id != NULL &&
        g_task_apis.recent_get_top_activity_type != NULL &&
        g_task_apis.recent_get_display_id != NULL &&
        g_task_apis.recent_get_configuration != NULL &&
        g_task_apis.cfg_get_window_config != NULL &&
        g_task_apis.wcfg_get_windowing_mode != NULL &&
        g_task_apis.bundle_default != NULL &&
        g_task_apis.bundle_drop != NULL &&
        g_task_apis.start_activity_from_recents != NULL;

    LOGI("task APIs ready=%d haptic=%p", g_task_apis.ready ? 1 : 0, (void *)g_task_apis.haptic_ext);
    pthread_mutex_unlock(&g_api_lock);
}
static void ensure_icon_apis(void) {
    pthread_mutex_lock(&g_api_lock);
    if (g_icon_apis.initialized) {
        pthread_mutex_unlock(&g_api_lock);
        return;
    }
    g_icon_apis.initialized = true;

    const char *gfx_lib = "/system_ext/lib64/libhyper_os_graphics_public.so";
    const char *sch_lib = "/system_ext/lib64/libhyper_os_schema_public.so";
    const char *ui_lib = "/system_ext/lib64/libhyper_os_ui_public.so";
    const char *bun_lib = "/system_ext/lib64/libhyper_os_bundle_public.so";
    const char *fnd_lib = "/system_ext/lib64/libhyper_os_foundation_public.so";
    const char *res_lib = "/system_ext/lib64/libhyper_os_resources_public.so";

    g_icon_apis.paint_init = (fn_RustPaint_init_t)resolve_public_sym(gfx_lib, "RustPaint_init");
    g_icon_apis.paint_drop = (fn_RustPaint_drop_t)resolve_public_sym(gfx_lib, "RustPaint_drop");
    g_icon_apis.paint_set_alpha =
        (fn_RustPaint_set_alpha_t)resolve_public_sym(gfx_lib, "RustPaint_set_alpha");
    g_icon_apis.paint_set_color =
        (fn_RustPaint_set_color_t)resolve_public_sym(gfx_lib, "RustPaint_set_color");
    g_icon_apis.paint_set_style =
        (fn_RustPaint_set_style_t)resolve_public_sym(gfx_lib, "RustPaint_set_style");
    g_icon_apis.paint_set_stroke_width =
        (fn_RustPaint_set_stroke_width_t)resolve_public_sym(gfx_lib, "RustPaint_set_stroke_width");
    g_icon_apis.paint_set_anti_alias =
        (fn_RustPaint_set_bool_t)resolve_public_sym(gfx_lib, "RustPaint_set_anti_alias");
    g_icon_apis.paint_set_filter_bitmap =
        (fn_RustPaint_set_bool_t)resolve_public_sym(gfx_lib, "RustPaint_set_filter_bitmap");
    g_icon_apis.paint_set_dither =
        (fn_RustPaint_set_bool_t)resolve_public_sym(gfx_lib, "RustPaint_set_dither");

    g_icon_apis.path_new = (fn_Path_new_t)resolve_public_sym(gfx_lib, "Path_new");
    g_icon_apis.path_drop = (fn_Path_drop_t)resolve_public_sym(gfx_lib, "Path_drop");
    g_icon_apis.path_reset = (fn_Path_reset_t)resolve_public_sym(gfx_lib, "Path_reset");
    g_icon_apis.path_move_to = (fn_Path_xy_t)resolve_public_sym(gfx_lib, "Path_move_to");
    g_icon_apis.path_line_to = (fn_Path_xy_t)resolve_public_sym(gfx_lib, "Path_line_to");
    g_icon_apis.path_quad_to = (fn_Path_quad_to_t)resolve_public_sym(gfx_lib, "Path_quad_to");
    g_icon_apis.path_cubic_to = (fn_Path_cubic_to_t)resolve_public_sym(gfx_lib, "Path_cubic_to");
    g_icon_apis.path_close = (fn_Path_close_t)resolve_public_sym(gfx_lib, "Path_close");

    g_icon_apis.canvas_init_raster =
        (fn_RustCanvas_init_raster_t)resolve_public_sym(gfx_lib, "RustCanvas_init_raster");
    g_icon_apis.canvas_drop = (fn_RustCanvas_drop_t)resolve_public_sym(gfx_lib, "RustCanvas_drop");
    g_icon_apis.canvas_draw_path =
        (fn_RustCanvas_draw_path_t)resolve_public_sym(gfx_lib, "RustCanvas_draw_path");
    g_icon_apis.canvas_draw_round_rect =
        (fn_RustCanvas_draw_round_rect_t)resolve_public_sym(gfx_lib, "RustCanvas_draw_round_rect");
    g_icon_apis.canvas_draw_bitmap_rect =
        (fn_RustCanvas_draw_bitmap_rect_t)resolve_public_sym(gfx_lib, "RustCanvas_draw_bitmap_rect");

    g_icon_apis.bf_opts_new =
        (fn_BitmapFactory_Options_new_t)resolve_public_sym(gfx_lib, "BitmapFactory_Options_new");
    g_icon_apis.bf_opts_destruct = (fn_BitmapFactory_Options_destruct_t)resolve_public_sym(
        gfx_lib, "BitmapFactory_Options_destruct");
    g_icon_apis.bf_opts_set_cfg = (fn_BitmapFactory_Options_set_i32_t)resolve_public_sym(
        gfx_lib, "BitmapFactory_Options_setInPreferredConfig_i32");
    g_icon_apis.bf_opts_set_premul = (fn_BitmapFactory_Options_set_bool_t)resolve_public_sym(
        gfx_lib, "BitmapFactory_Options_setPremultiplied");
    g_icon_apis.bf_decode_bytes = (fn_bitmap_factory_decode_byte_array_reuse_t)resolve_public_sym(
        gfx_lib, "bitmap_factory_decode_byte_array_reuse");
    g_icon_apis.bf_res_get_bmp = (fn_BitmapFactory_Result_get_bitmap_t)resolve_public_sym(
        gfx_lib, "BitmapFactory_Result_get_bitmap");
    g_icon_apis.bf_res_destruct = (fn_BitmapFactory_Result_destruct_t)resolve_public_sym(
        gfx_lib, "BitmapFactory_Result_destruct");

    g_icon_apis.bmp_create =
        (fn_RustBitmap_create_t)resolve_public_sym(gfx_lib, "RustBitmap_create");
    g_icon_apis.bmp_copy = (fn_RustBitmap_copy_t)resolve_public_sym(gfx_lib, "RustBitmap_copy");
    g_icon_apis.bmp_get_w =
        (fn_RustBitmap_get_i32_t)resolve_public_sym(gfx_lib, "RustBitmap_getWidth");
    g_icon_apis.bmp_get_h =
        (fn_RustBitmap_get_i32_t)resolve_public_sym(gfx_lib, "RustBitmap_getHeight");
    g_icon_apis.bmp_get_row_bytes =
        (fn_RustBitmap_get_i32_t)resolve_public_sym(gfx_lib, "RustBitmap_getRowBytes");
    g_icon_apis.bmp_config =
        (fn_RustBitmap_get_i32_t)resolve_public_sym(gfx_lib, "RustBitmap_config");
    g_icon_apis.bmp_is_recycled =
        (fn_RustBitmap_get_bool_t)resolve_public_sym(gfx_lib, "RustBitmap_isRecycled");
    g_icon_apis.bmp_is_premul =
        (fn_RustBitmap_get_bool_t)resolve_public_sym(gfx_lib, "RustBitmap_isPremultiplied");
    g_icon_apis.bmp_set_premul =
        (fn_RustBitmap_set_bool_t)resolve_public_sym(gfx_lib, "RustBitmap_setPremultiplied");
    g_icon_apis.bmp_set_has_alpha =
        (fn_RustBitmap_set_bool_t)resolve_public_sym(gfx_lib, "RustBitmap_setHasAlpha");
    g_icon_apis.bmp_copy_to_buf = (fn_RustBitmap_copyPixelsToBuffer_t)resolve_public_sym(
        gfx_lib, "RustBitmap_copyPixelsToBuffer");
    g_icon_apis.bmp_copy_from_buf = (fn_RustBitmap_copyPixelsFromBuffer_t)resolve_public_sym(
        gfx_lib, "RustBitmap_copyPixelsFromBuffer");

    /* Schema (note: RustBitmap_destruct lives here) */
    g_icon_apis.bmp_destruct =
        (fn_RustBitmap_destruct_t)resolve_public_sym(sch_lib, "RustBitmap_destruct");
    g_icon_apis.cn_get_pkg =
        (fn_ComponentName_get_str_t)resolve_public_sym(sch_lib, "ComponentName_get_package_name");
    g_icon_apis.cn_get_cls =
        (fn_ComponentName_get_str_t)resolve_public_sym(sch_lib, "ComponentName_get_class_name");
    g_icon_apis.intent_get_component =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(sch_lib, "Intent_get_component");
    g_icon_apis.act_get_icon_res =
        (fn_Info_get_u32_t)resolve_public_sym(sch_lib, "ActivityInfo_get_icon_resource");
    g_icon_apis.app_get_icon_res =
        (fn_Info_get_u32_t)resolve_public_sym(sch_lib, "ApplicationInfo_get_iconRes");
    g_icon_apis.app_get_round_icon_res =
        (fn_Info_get_u32_t)resolve_public_sym(sch_lib, "ApplicationInfo_get_roundIconRes");
    g_icon_apis.app_get_source_dir = (fn_ApplicationInfo_get_sourceDir_t)resolve_public_sym(
        sch_lib, "ApplicationInfo_get_sourceDir");
    g_icon_apis.app_get_split_source_dirs =
        (fn_ApplicationInfo_get_splitSourceDirs_t)resolve_public_sym(
            sch_lib, "ApplicationInfo_get_splitSourceDirs");
    g_icon_apis.app_drop = (fn_Ptr_drop_t)resolve_public_sym(sch_lib, "ApplicationInfo_drop");

    /* UI */
    g_icon_apis.recent_get_base_activity =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_base_activity");
    g_icon_apis.recent_get_top_activity =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_top_activity");
    g_icon_apis.recent_get_base_intent =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_baseIntent");
    g_icon_apis.recent_get_top_activity_info =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_top_activity_info");
    g_icon_apis.recent_get_task_desc =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "RecentTaskInfo_get_task_description");
    g_icon_apis.td_get_in_memory_icon =
        (fn_TaskInfo_get_ptr_t)resolve_public_sym(ui_lib, "TaskDescription_get_in_memory_icon");

    /* Bundle */
    g_icon_apis.pm_get_app_info = (fn_PackageManager_get_application_info_t)resolve_public_sym(
        bun_lib, "PackageManager_get_application_info");

    /* Foundation (direct unhooked lookups) */
    g_icon_apis.am_new =
        (fn_SafeOwnedAssetManager_new_t)resolve_direct_lib_sym(fnd_lib, "SafeOwnedAssetManager_new");
    g_icon_apis.am_add_path = (fn_SafeOwnedAssetManager_add_asset_path_t)resolve_direct_lib_sym(
        fnd_lib, "SafeOwnedAssetManager_add_asset_path");
    g_icon_apis.am_delete = (fn_SafeOwnedAssetManager_delete_t)resolve_direct_lib_sym(
        fnd_lib, "SafeOwnedAssetManager_delete");

    /* Resources (direct unhooked lookups) */
    g_icon_apis.res_load_drawable =
        (fn_Resources_load_drawable_t)resolve_direct_lib_sym(res_lib, "Resources_load_drawable");
    g_icon_apis.res_get_drawable_for_density =
        (fn_Resources_get_drawable_for_density_t)resolve_direct_lib_sym(
            res_lib, "Resources_get_drawable_for_density");
    g_icon_apis.res_get_color =
        (fn_Resources_get_color_t)resolve_direct_lib_sym(res_lib, "Resources_get_color");
    g_icon_apis.res_get_csl =
        (fn_Resources_get_csl_t)resolve_direct_lib_sym(res_lib, "Resources_get_color_state_list");
    g_icon_apis.csl_get_default_color = (fn_ColorStateList_get_default_color_t)resolve_direct_lib_sym(
        res_lib, "ColorStateList_get_default_color");
    g_icon_apis.csl_drop =
        (fn_Ptr_drop_t)resolve_direct_lib_sym(res_lib, "ColorStateList_drop2");
    g_icon_apis.res_get_config =
        (fn_Resources_get_config_t)resolve_direct_lib_sym(res_lib, "Resources_get_configuration");
    g_icon_apis.res_get_metrics =
        (fn_Resources_get_metrics_t)resolve_direct_lib_sym(res_lib, "Resources_get_display_metrics");
    g_icon_apis.res_with_config =
        (fn_Resources_with_config_t)resolve_direct_lib_sym(res_lib, "Resources_with_configuration");
    g_icon_apis.res_drop = (fn_Ptr_drop_t)resolve_direct_lib_sym(res_lib, "Resources_drop");
    g_icon_apis.drawable_drop = (fn_Ptr_drop_t)resolve_direct_lib_sym(res_lib, "Drawable_drop");
    g_icon_apis.drawable_get_data =
        (fn_Drawable_get_data_t)resolve_direct_lib_sym(res_lib, "Drawable_get_data");
    g_icon_apis.drawable_is_color =
        (fn_Drawable_get_bool_t)resolve_direct_lib_sym(res_lib, "Drawable_is_color_drawable");
    g_icon_apis.drawable_color_value =
        (fn_Drawable_color_value_t)resolve_direct_lib_sym(res_lib, "Drawable_color_value");
    g_icon_apis.drawable_is_empty =
        (fn_Drawable_get_bool_t)resolve_direct_lib_sym(res_lib, "Drawable_is_empty");

    g_icon_apis.render_ready =
        g_icon_apis.paint_init != NULL &&
        g_icon_apis.paint_set_alpha != NULL &&
        g_icon_apis.paint_set_color != NULL &&
        g_icon_apis.paint_set_style != NULL &&
        g_icon_apis.paint_set_stroke_width != NULL &&
        g_icon_apis.paint_set_anti_alias != NULL &&
        g_icon_apis.paint_set_filter_bitmap != NULL &&
        g_icon_apis.paint_set_dither != NULL &&
        g_icon_apis.path_new != NULL &&
        g_icon_apis.path_drop != NULL &&
        g_icon_apis.path_move_to != NULL &&
        g_icon_apis.path_line_to != NULL &&
        g_icon_apis.canvas_draw_path != NULL &&
        g_icon_apis.canvas_draw_round_rect != NULL &&
        g_icon_apis.canvas_draw_bitmap_rect != NULL;

    g_icon_apis.decode_ready =
        g_icon_apis.bf_decode_bytes != NULL &&
        g_icon_apis.bf_res_get_bmp != NULL &&
        g_icon_apis.bf_res_destruct != NULL &&
        g_icon_apis.bmp_create != NULL &&
        g_icon_apis.bmp_get_w != NULL &&
        g_icon_apis.bmp_get_h != NULL &&
        g_icon_apis.bmp_get_row_bytes != NULL &&
        g_icon_apis.bmp_config != NULL &&
        g_icon_apis.bmp_is_recycled != NULL &&
        g_icon_apis.bmp_is_premul != NULL &&
        g_icon_apis.bmp_set_premul != NULL &&
        g_icon_apis.bmp_set_has_alpha != NULL &&
        g_icon_apis.bmp_copy_to_buf != NULL &&
        g_icon_apis.bmp_copy_from_buf != NULL &&
        g_icon_apis.bmp_destruct != NULL;

    g_icon_apis.tier3_ready =
        g_icon_apis.res_load_drawable != NULL &&
        g_icon_apis.res_drop != NULL &&
        g_icon_apis.drawable_drop != NULL &&
        g_icon_apis.drawable_get_data != NULL &&
        g_icon_apis.drawable_is_color != NULL &&
        g_icon_apis.drawable_color_value != NULL &&
        g_icon_apis.drawable_is_empty != NULL;

    g_icon_apis.canvas_raster_ready =
        g_icon_apis.render_ready &&
        g_icon_apis.decode_ready &&
        g_icon_apis.paint_drop != NULL &&
        g_icon_apis.canvas_init_raster != NULL &&
        g_icon_apis.canvas_drop != NULL &&
        g_icon_apis.path_quad_to != NULL &&
        g_icon_apis.path_cubic_to != NULL &&
        g_icon_apis.path_close != NULL;

    g_icon_apis.split_res_ready =
        g_icon_apis.am_new != NULL &&
        g_icon_apis.am_add_path != NULL &&
        g_icon_apis.am_delete != NULL &&
        g_icon_apis.res_get_config != NULL &&
        g_icon_apis.res_get_metrics != NULL &&
        g_icon_apis.res_with_config != NULL &&
        g_icon_apis.app_get_source_dir != NULL &&
        g_icon_apis.app_get_split_source_dirs != NULL;

    LOGI("icon APIs render=%d decode=%d tier3=%d raster=%d split=%d get_res=%p",
         g_icon_apis.render_ready ? 1 : 0,
         g_icon_apis.decode_ready ? 1 : 0,
         g_icon_apis.tier3_ready ? 1 : 0,
         g_icon_apis.canvas_raster_ready ? 1 : 0,
         g_icon_apis.split_res_ready ? 1 : 0,
         (void *)g_get_resources_fn);
    pthread_mutex_unlock(&g_api_lock);
}


static void my_paint_set_style(void *paint, uint8_t style) {
    struct RResEmpty r = g_icon_apis.paint_set_style(paint, style);
    if (r.tag != 0) {
        drop_rvec_like(&r.err, r.err.vtable);
    }
}

/* ---------------- Image Processing & Multi-Tier Icon Loader ---------------- */

static void drop_anyhow_error_box(void *err_box) {
    if (err_box == NULL) {
        return;
    }
    void **vtable = *(void ***)err_box;
    if (vtable != NULL && vtable[0] != NULL) {
        ((void (*)(void *))vtable[0])(err_box);
    }
}

static bool is_png_bytes(const uint8_t *p, size_t n) {
    static const uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    return p != NULL && n >= 8 && memcmp(p, kPngMagic, 8) == 0;
}

static bool is_webp_bytes(const uint8_t *p, size_t n) {
    return p != NULL && n >= 12 && memcmp(p, "RIFF", 4) == 0 && memcmp(p + 8, "WEBP", 4) == 0;
}

static bool is_jpeg_bytes(const uint8_t *p, size_t n) {
    return p != NULL && n >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF;
}

static bool is_raster_bytes(const uint8_t *p, size_t n) {
    return is_png_bytes(p, n) || is_webp_bytes(p, n) || is_jpeg_bytes(p, n);
}

static bool is_binary_xml_bytes(const uint8_t *p, size_t n) {
    return p != NULL && n >= 4 && p[0] == 0x03 && p[1] == 0x00 && p[2] == 0x08 && p[3] == 0x00;
}

static bool is_safe_icon_filename(const char *s) {
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    size_t len = strlen(s);
    if (len >= 120) {
        return false;
    }
    if (strchr(s, '/') != NULL || strchr(s, '\\') != NULL || strstr(s, "..") != NULL) {
        return false;
    }
    return true;
}

static uint8_t *read_file_bytes(const char *path, size_t *out_len) {
    if (path == NULL || out_len == NULL) {
        return NULL;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    size_t cap = 16384;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (buf == NULL) {
        close(fd);
        return NULL;
    }
    for (;;) {
        if (len == cap) {
            if (cap >= ICON_MAX_FILE_BYTES) {
                free(buf);
                close(fd);
                return NULL;
            }
            size_t new_cap = cap * 2;
            if (new_cap > ICON_MAX_FILE_BYTES) {
                new_cap = ICON_MAX_FILE_BYTES;
            }
            uint8_t *grown = (uint8_t *)realloc(buf, new_cap);
            if (grown == NULL) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = grown;
            cap = new_cap;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    close(fd);
    if (len == 0) {
        free(buf);
        return NULL;
    }
    *out_len = len;
    return buf;
}

static bool extract_rgba_from_rust_bitmap(const void *bmp,
                                          uint8_t **out_rgba,
                                          int *out_w,
                                          int *out_h) {
    if (bmp == NULL || out_rgba == NULL || out_w == NULL || out_h == NULL) {
        return false;
    }
    if (!g_icon_apis.decode_ready) {
        return false;
    }
    if (g_icon_apis.bmp_is_recycled(bmp)) {
        return false;
    }

    void *tmp_copy = NULL;
    const void *src = bmp;
    if (g_icon_apis.bmp_config(bmp) != BITMAP_CONFIG_ARGB_8888) {
        if (g_icon_apis.bmp_copy == NULL) {
            return false;
        }
        struct RResPtr cr = g_icon_apis.bmp_copy(bmp, BITMAP_CONFIG_ARGB_8888, 0);
        if (cr.tag != 0) {
            drop_rvec_like(&cr.u.err, cr.u.err.vtable);
            return false;
        }
        tmp_copy = cr.u.ptr;
        if (tmp_copy == NULL) {
            return false;
        }
        src = tmp_copy;
    }

    int w = g_icon_apis.bmp_get_w(src);
    int h = g_icon_apis.bmp_get_h(src);
    int row_bytes = g_icon_apis.bmp_get_row_bytes(src);
    bool ok = false;

    if (w > 0 && h > 0 && w <= ICON_MAX_SRC_DIM && h <= ICON_MAX_SRC_DIM &&
        row_bytes >= w * 4 && (size_t)row_bytes * (size_t)h <= 16u * 1024u * 1024u) {
        size_t raw_sz = (size_t)row_bytes * (size_t)h;
        size_t tight_sz = (size_t)w * (size_t)h * 4u;
        uint8_t *raw = (uint8_t *)malloc(raw_sz);
        uint8_t *tight = (uint8_t *)malloc(tight_sz);
        if (raw != NULL && tight != NULL) {
            g_icon_apis.bmp_copy_to_buf(src, raw);
            bool premul = g_icon_apis.bmp_is_premul(src) != 0;
            for (int y = 0; y < h; y++) {
                const uint8_t *sr = raw + (size_t)y * (size_t)row_bytes;
                uint8_t *dr = tight + (size_t)y * (size_t)w * 4u;
                if (premul) {
                    memcpy(dr, sr, (size_t)w * 4u);
                } else {
                    for (int x = 0; x < w; x++) {
                        uint32_t a = sr[x * 4 + 3];
                        dr[x * 4 + 0] = (uint8_t)((sr[x * 4 + 0] * a + 127u) / 255u);
                        dr[x * 4 + 1] = (uint8_t)((sr[x * 4 + 1] * a + 127u) / 255u);
                        dr[x * 4 + 2] = (uint8_t)((sr[x * 4 + 2] * a + 127u) / 255u);
                        dr[x * 4 + 3] = (uint8_t)a;
                    }
                }
            }
            *out_rgba = tight;
            *out_w = w;
            *out_h = h;
            tight = NULL;
            ok = true;
        }
        free(raw);
        free(tight);
    }

    if (tmp_copy != NULL) {
        g_icon_apis.bmp_destruct(tmp_copy);
    }
    return ok;
}

static bool decode_bytes_to_rgba(const uint8_t *data,
                                 size_t len,
                                 uint8_t **out_rgba,
                                 int *out_w,
                                 int *out_h) {
    if (!g_icon_apis.decode_ready || data == NULL || len == 0) {
        return false;
    }
    void *opts = NULL;
    if (g_icon_apis.bf_opts_new != NULL) {
        opts = g_icon_apis.bf_opts_new();
        if (opts != NULL) {
            if (g_icon_apis.bf_opts_set_cfg != NULL) {
                g_icon_apis.bf_opts_set_cfg(opts, BITMAP_CONFIG_ARGB_8888);
            }
            if (g_icon_apis.bf_opts_set_premul != NULL) {
                g_icon_apis.bf_opts_set_premul(opts, 1);
            }
        }
    }

    void *res = g_icon_apis.bf_decode_bytes(data, len, opts, NULL);
    if (opts != NULL && g_icon_apis.bf_opts_destruct != NULL) {
        g_icon_apis.bf_opts_destruct(opts);
    }
    if (res == NULL) {
        return false;
    }

    bool ok = false;
    const void *bmp = g_icon_apis.bf_res_get_bmp(res);
    if (bmp != NULL) {
        ok = extract_rgba_from_rust_bitmap(bmp, out_rgba, out_w, out_h);
    }
    g_icon_apis.bf_res_destruct(res);
    return ok;
}

static void blit_rgba_into_rect(uint8_t *dst_96,
                                const uint8_t *src,
                                int sw,
                                int sh,
                                float dst_x,
                                float dst_y,
                                float dst_w,
                                float dst_h,
                                bool alpha_blend) {
    if (dst_96 == NULL || src == NULL || sw <= 0 || sh <= 0 ||
        dst_w <= 0.0f || dst_h <= 0.0f) {
        return;
    }

    int x_start = (int)dst_x;
    if (dst_x < 0.0f || x_start < 0) {
        x_start = 0;
    }
    int x_end = (int)(dst_x + dst_w + 0.9999f);
    if (x_end > ICON_OUT_SIZE) {
        x_end = ICON_OUT_SIZE;
    }
    int y_start = (int)dst_y;
    if (dst_y < 0.0f || y_start < 0) {
        y_start = 0;
    }
    int y_end = (int)(dst_y + dst_h + 0.9999f);
    if (y_end > ICON_OUT_SIZE) {
        y_end = ICON_OUT_SIZE;
    }

    for (int dy = y_start; dy < y_end; dy++) {
        float y_lo = (float)dy > dst_y ? (float)dy : dst_y;
        float y_hi = (float)(dy + 1) < dst_y + dst_h ? (float)(dy + 1) : dst_y + dst_h;
        float cov_y = my_clampf(y_hi - y_lo, 0.0f, 1.0f);
        if (cov_y <= 0.0f) {
            continue;
        }
        float sy = (((float)dy + 0.5f - dst_y) / dst_h) * (float)sh - 0.5f;
        sy = my_clampf(sy, 0.0f, (float)(sh - 1));
        int y0 = (int)sy;
        int y1 = y0 + 1 < sh ? y0 + 1 : y0;
        float wy = sy - (float)y0;
        float iwy = 1.0f - wy;

        for (int dx = x_start; dx < x_end; dx++) {
            float x_lo = (float)dx > dst_x ? (float)dx : dst_x;
            float x_hi = (float)(dx + 1) < dst_x + dst_w ? (float)(dx + 1) : dst_x + dst_w;
            float cov = cov_y * my_clampf(x_hi - x_lo, 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            float sx = (((float)dx + 0.5f - dst_x) / dst_w) * (float)sw - 0.5f;
            sx = my_clampf(sx, 0.0f, (float)(sw - 1));
            int x0 = (int)sx;
            int x1 = x0 + 1 < sw ? x0 + 1 : x0;
            float wx = sx - (float)x0;
            float iwx = 1.0f - wx;

            const uint8_t *p00 = src + ((size_t)y0 * (size_t)sw + (size_t)x0) * 4u;
            const uint8_t *p10 = src + ((size_t)y0 * (size_t)sw + (size_t)x1) * 4u;
            const uint8_t *p01 = src + ((size_t)y1 * (size_t)sw + (size_t)x0) * 4u;
            const uint8_t *p11 = src + ((size_t)y1 * (size_t)sw + (size_t)x1) * 4u;

            float w00 = iwx * iwy;
            float w10 = wx * iwy;
            float w01 = iwx * wy;
            float w11 = wx * wy;

            float sr = (w00 * p00[0] + w10 * p10[0] + w01 * p01[0] + w11 * p11[0]) * cov;
            float sg = (w00 * p00[1] + w10 * p10[1] + w01 * p01[1] + w11 * p11[1]) * cov;
            float sb = (w00 * p00[2] + w10 * p10[2] + w01 * p01[2] + w11 * p11[2]) * cov;
            float sa = (w00 * p00[3] + w10 * p10[3] + w01 * p01[3] + w11 * p11[3]) * cov;

            uint8_t *dp = dst_96 + ((size_t)dy * ICON_OUT_SIZE + (size_t)dx) * 4u;
            if (!alpha_blend) {
                uint8_t a = (uint8_t)my_clampf(sa + 0.5f, 0.0f, 255.0f);
                dp[0] = (uint8_t)my_clampf(sr + 0.5f, 0.0f, (float)a);
                dp[1] = (uint8_t)my_clampf(sg + 0.5f, 0.0f, (float)a);
                dp[2] = (uint8_t)my_clampf(sb + 0.5f, 0.0f, (float)a);
                dp[3] = a;
            } else {
                float inv_a = 1.0f - my_clampf(sa / 255.0f, 0.0f, 1.0f);
                float oa = sa + (float)dp[3] * inv_a;
                uint8_t a = (uint8_t)my_clampf(oa + 0.5f, 0.0f, 255.0f);
                dp[0] = (uint8_t)my_clampf(sr + (float)dp[0] * inv_a + 0.5f, 0.0f, (float)a);
                dp[1] = (uint8_t)my_clampf(sg + (float)dp[1] * inv_a + 0.5f, 0.0f, (float)a);
                dp[2] = (uint8_t)my_clampf(sb + (float)dp[2] * inv_a + 0.5f, 0.0f, (float)a);
                dp[3] = a;
            }
        }
    }
}

static void fill_rect_rgba96(uint8_t *dst_96,
                             float dst_x,
                             float dst_y,
                             float dst_w,
                             float dst_h,
                             uint32_t argb,
                             bool alpha_blend) {
    if (dst_96 == NULL || dst_w <= 0.0f || dst_h <= 0.0f) {
        return;
    }
    uint32_t a8 = (argb >> 24) & 0xFFu;
    uint32_t r8 = (argb >> 16) & 0xFFu;
    uint32_t g8 = (argb >> 8) & 0xFFu;
    uint32_t b8 = argb & 0xFFu;
    float fa = (float)a8;
    float fr = (float)((r8 * a8 + 127u) / 255u);
    float fg = (float)((g8 * a8 + 127u) / 255u);
    float fb = (float)((b8 * a8 + 127u) / 255u);

    int x_start = dst_x < 0.0f ? 0 : (int)dst_x;
    int x_end = (int)(dst_x + dst_w + 0.9999f);
    if (x_end > ICON_OUT_SIZE) {
        x_end = ICON_OUT_SIZE;
    }
    int y_start = dst_y < 0.0f ? 0 : (int)dst_y;
    int y_end = (int)(dst_y + dst_h + 0.9999f);
    if (y_end > ICON_OUT_SIZE) {
        y_end = ICON_OUT_SIZE;
    }

    for (int dy = y_start; dy < y_end; dy++) {
        float y_lo = (float)dy > dst_y ? (float)dy : dst_y;
        float y_hi = (float)(dy + 1) < dst_y + dst_h ? (float)(dy + 1) : dst_y + dst_h;
        float cov_y = my_clampf(y_hi - y_lo, 0.0f, 1.0f);
        if (cov_y <= 0.0f) {
            continue;
        }
        for (int dx = x_start; dx < x_end; dx++) {
            float x_lo = (float)dx > dst_x ? (float)dx : dst_x;
            float x_hi = (float)(dx + 1) < dst_x + dst_w ? (float)(dx + 1) : dst_x + dst_w;
            float cov = cov_y * my_clampf(x_hi - x_lo, 0.0f, 1.0f);
            if (cov <= 0.0f) {
                continue;
            }
            float sa = fa * cov;
            float sr = fr * cov;
            float sg = fg * cov;
            float sb = fb * cov;
            uint8_t *dp = dst_96 + ((size_t)dy * ICON_OUT_SIZE + (size_t)dx) * 4u;
            if (!alpha_blend) {
                uint8_t a = (uint8_t)my_clampf(sa + 0.5f, 0.0f, 255.0f);
                dp[0] = (uint8_t)my_clampf(sr + 0.5f, 0.0f, (float)a);
                dp[1] = (uint8_t)my_clampf(sg + 0.5f, 0.0f, (float)a);
                dp[2] = (uint8_t)my_clampf(sb + 0.5f, 0.0f, (float)a);
                dp[3] = a;
            } else {
                float inv_a = 1.0f - my_clampf(sa / 255.0f, 0.0f, 1.0f);
                uint8_t a = (uint8_t)my_clampf(sa + (float)dp[3] * inv_a + 0.5f, 0.0f, 255.0f);
                dp[0] = (uint8_t)my_clampf(sr + (float)dp[0] * inv_a + 0.5f, 0.0f, (float)a);
                dp[1] = (uint8_t)my_clampf(sg + (float)dp[1] * inv_a + 0.5f, 0.0f, (float)a);
                dp[2] = (uint8_t)my_clampf(sb + (float)dp[2] * inv_a + 0.5f, 0.0f, (float)a);
                dp[3] = a;
            }
        }
    }
}

static void apply_miui_squircle_mask(uint8_t *rgba_96) {
    const float half = (float)ICON_OUT_SIZE * 0.5f;
    const float edge = 0.96f;
    const float aa_w = 0.032f;
    const float edge_hi = edge + aa_w * 0.5f;

    for (int y = 0; y < ICON_OUT_SIZE; y++) {
        float ny = ((float)y + 0.5f) / half - 1.0f;
        float v = my_fabsf(ny);
        float v4 = v * v;
        v4 = v4 * v4;
        for (int x = 0; x < ICON_OUT_SIZE; x++) {
            float nx = ((float)x + 0.5f) / half - 1.0f;
            float u = my_fabsf(nx);
            float u4 = u * u;
            u4 = u4 * u4;
            float r = my_sqrtf(my_sqrtf(u4 + v4));
            float cov = my_clampf((edge_hi - r) / aa_w, 0.0f, 1.0f);
            uint8_t *p = rgba_96 + ((size_t)y * ICON_OUT_SIZE + (size_t)x) * 4u;
            if (cov <= 0.0f) {
                p[0] = p[1] = p[2] = p[3] = 0;
            } else if (cov < 1.0f) {
                uint8_t a = (uint8_t)((float)p[3] * cov + 0.5f);
                p[0] = (uint8_t)my_clampf((float)p[0] * cov + 0.5f, 0.0f, (float)a);
                p[1] = (uint8_t)my_clampf((float)p[1] * cov + 0.5f, 0.0f, (float)a);
                p[2] = (uint8_t)my_clampf((float)p[2] * cov + 0.5f, 0.0f, (float)a);
                p[3] = a;
            }
        }
    }
}

static void *create_rust_bitmap_from_rgba96(const uint8_t *rgba_96) {
    if (!g_icon_apis.decode_ready || rgba_96 == NULL) {
        return NULL;
    }
    struct RResPtr cr = g_icon_apis.bmp_create(ICON_OUT_SIZE,
                                               ICON_OUT_SIZE,
                                               BITMAP_CONFIG_ARGB_8888,
                                               BITMAP_DEFAULT_DENSITY,
                                               1);
    if (cr.tag != 0) {
        drop_rvec_like(&cr.u.err, cr.u.err.vtable);
        return NULL;
    }
    void *bmp = cr.u.ptr;
    if (bmp == NULL) {
        return NULL;
    }
    g_icon_apis.bmp_set_has_alpha(bmp, 1);
    g_icon_apis.bmp_set_premul(bmp, 1);
    g_icon_apis.bmp_copy_from_buf(bmp, rgba_96);
    return bmp;
}

static bool try_load_mod_icon_png(const char *name, uint8_t *canvas_96) {
    if (!is_safe_icon_filename(name)) {
        return false;
    }
    char path[256];
    int n = snprintf(path, sizeof(path), "%s/%s.png", MIUI_MOD_ICONS_DIR, name);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return false;
    }
    size_t fsz = 0;
    uint8_t *fbuf = read_file_bytes(path, &fsz);
    if (fbuf == NULL) {
        return false;
    }
    uint8_t *rgba = NULL;
    int sw = 0, sh = 0;
    bool ok = false;
    if (decode_bytes_to_rgba(fbuf, fsz, &rgba, &sw, &sh)) {
        blit_rgba_into_rect(canvas_96, rgba, sw, sh,
                            0.0f, 0.0f, (float)ICON_OUT_SIZE, (float)ICON_OUT_SIZE, false);
        free(rgba);
        ok = true;
    }
    free(fbuf);
    return ok;
}

/* ---------------- Active MIUI Theme ZIP (/data/system/theme/icons) ---------------- */

struct ThemeZipEntry {
    char *name;
    uint32_t local_off;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint16_t method;
};

struct ThemeZipIndex {
    int64_t mtime_sec;
    int64_t file_size;
    struct ThemeZipEntry *entries;
    size_t count;
};

static struct ThemeZipIndex g_theme_zip = {0, 0, NULL, 0};

struct MiniZStream {
    const uint8_t *next_in;
    unsigned int avail_in;
    unsigned long total_in;
    uint8_t *next_out;
    unsigned int avail_out;
    unsigned long total_out;
    const char *msg;
    void *state;
    void *zalloc;
    void *zfree;
    void *opaque;
    int data_type;
    unsigned long adler;
    unsigned long reserved;
};

typedef int (*fn_inflateInit2_t)(struct MiniZStream *strm, int windowBits,
                                 const char *version, int stream_size);
typedef int (*fn_inflate_t)(struct MiniZStream *strm, int flush);
typedef int (*fn_inflateEnd_t)(struct MiniZStream *strm);

static uint16_t zip_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t zip_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool theme_pread_all(int fd, void *buf, size_t len, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, p + done, len - done, (off_t)(off + done));
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

static void theme_zip_clear_locked(void) {
    if (g_theme_zip.entries != NULL) {
        for (size_t i = 0; i < g_theme_zip.count; i++) {
            free(g_theme_zip.entries[i].name);
        }
        free(g_theme_zip.entries);
        g_theme_zip.entries = NULL;
    }
    g_theme_zip.count = 0;
    g_theme_zip.mtime_sec = 0;
    g_theme_zip.file_size = 0;
}

static void icon_cache_clear_all(void) {
    pthread_mutex_lock(&g_icon_lock);
    for (int i = 0; i < ICON_CACHE_CAP; i++) {
        g_icon_cache[i].valid = false;
    }
    pthread_mutex_unlock(&g_icon_lock);
}

static bool theme_zip_refresh_locked(void) {
    struct stat st;
    if (stat(MIUI_ACTIVE_THEME_ICONS_ZIP, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 22) {
        if (g_theme_zip.count > 0) {
            theme_zip_clear_locked();
            icon_cache_clear_all();
        }
        return false;
    }
    if (g_theme_zip.mtime_sec == (int64_t)st.st_mtime &&
        g_theme_zip.file_size == (int64_t)st.st_size &&
        g_theme_zip.entries != NULL) {
        return true;
    }

    theme_zip_clear_locked();
    icon_cache_clear_all();

    int fd = open(MIUI_ACTIVE_THEME_ICONS_ZIP, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    size_t tail_len = (size_t)(st.st_size < 65557 ? st.st_size : 65557);
    uint64_t tail_off = (uint64_t)st.st_size - tail_len;
    uint8_t *tail = (uint8_t *)malloc(tail_len);
    if (tail == NULL || !theme_pread_all(fd, tail, tail_len, tail_off)) {
        free(tail);
        close(fd);
        return false;
    }

    int64_t eocd_pos = -1;
    for (int64_t i = (int64_t)tail_len - 22; i >= 0; i--) {
        if (zip_le32(tail + i) == 0x06054b50u) {
            eocd_pos = i;
            break;
        }
    }
    if (eocd_pos < 0) {
        free(tail);
        close(fd);
        return false;
    }
    uint32_t cd_size = zip_le32(tail + eocd_pos + 12);
    uint32_t cd_off = zip_le32(tail + eocd_pos + 16);
    uint16_t total_entries = zip_le16(tail + eocd_pos + 10);
    free(tail);

    if (cd_size == 0 || cd_size > 8u * 1024u * 1024u ||
        (uint64_t)cd_off + cd_size > (uint64_t)st.st_size) {
        close(fd);
        return false;
    }

    uint8_t *cd = (uint8_t *)malloc(cd_size);
    if (cd == NULL || !theme_pread_all(fd, cd, cd_size, cd_off)) {
        free(cd);
        close(fd);
        return false;
    }
    close(fd);

    size_t cap = total_entries > 0 ? total_entries : 64;
    struct ThemeZipEntry *arr = (struct ThemeZipEntry *)calloc(cap, sizeof(*arr));
    if (arr == NULL) {
        free(cd);
        return false;
    }

    size_t count = 0;
    size_t pos = 0;
    while (pos + 46 <= cd_size && count < cap) {
        if (zip_le32(cd + pos) != 0x02014b50u) break;
        uint16_t method = zip_le16(cd + pos + 10);
        uint32_t comp_sz = zip_le32(cd + pos + 20);
        uint32_t uncomp_sz = zip_le32(cd + pos + 24);
        uint16_t name_len = zip_le16(cd + pos + 28);
        uint16_t extra_len = zip_le16(cd + pos + 30);
        uint16_t cmt_len = zip_le16(cd + pos + 32);
        uint32_t local_off = zip_le32(cd + pos + 42);
        size_t next = pos + 46u + name_len + extra_len + cmt_len;
        if (next > cd_size) break;
        if ((method == 0 || method == 8) && name_len > 4 && name_len < 256 &&
            uncomp_sz > 0 && uncomp_sz <= ICON_MAX_FILE_BYTES &&
            memcmp(cd + pos + 46 + name_len - 4, ".png", 4) == 0) {
            char *nm = (char *)malloc((size_t)name_len + 1u);
            if (nm != NULL) {
                memcpy(nm, cd + pos + 46, name_len);
                nm[name_len] = '\0';
                arr[count].name = nm;
                arr[count].local_off = local_off;
                arr[count].comp_size = comp_sz;
                arr[count].uncomp_size = uncomp_sz;
                arr[count].method = method;
                count++;
            }
        }
        pos = next;
    }
    free(cd);

    g_theme_zip.entries = arr;
    g_theme_zip.count = count;
    g_theme_zip.mtime_sec = (int64_t)st.st_mtime;
    g_theme_zip.file_size = (int64_t)st.st_size;
    LOGI("indexed active theme icons zip: %zu png entries", count);
    return count > 0;
}

static uint8_t *theme_zip_read_entry_locked(int fd, const char *entry_name, size_t *out_len) {
    const struct ThemeZipEntry *hit = NULL;
    for (size_t i = 0; i < g_theme_zip.count; i++) {
        if (strcmp(g_theme_zip.entries[i].name, entry_name) == 0) {
            hit = &g_theme_zip.entries[i];
            break;
        }
    }
    if (hit == NULL) return NULL;

    uint8_t lhdr[30];
    if (!theme_pread_all(fd, lhdr, sizeof(lhdr), hit->local_off) ||
        zip_le32(lhdr) != 0x04034b50u) {
        return NULL;
    }
    uint64_t data_off = (uint64_t)hit->local_off + 30u + zip_le16(lhdr + 26) + zip_le16(lhdr + 28);
    if (hit->method == 0) {
        uint8_t *buf = (uint8_t *)malloc(hit->uncomp_size);
        if (buf == NULL || !theme_pread_all(fd, buf, hit->uncomp_size, data_off)) {
            free(buf);
            return NULL;
        }
        *out_len = hit->uncomp_size;
        return buf;
    }
    if (hit->method == 8) {
        uint8_t *cbuf = (uint8_t *)malloc(hit->comp_size);
        if (cbuf == NULL || !theme_pread_all(fd, cbuf, hit->comp_size, data_off)) {
            free(cbuf);
            return NULL;
        }
        uint8_t *ubuf = (uint8_t *)malloc(hit->uncomp_size);
        if (ubuf == NULL) {
            free(cbuf);
            return NULL;
        }
        fn_inflateInit2_t p_init2 = (fn_inflateInit2_t)resolve_public_sym("/system/lib64/libz.so", "inflateInit2_");
        fn_inflate_t p_inf = (fn_inflate_t)resolve_public_sym("/system/lib64/libz.so", "inflate");
        fn_inflateEnd_t p_end = (fn_inflateEnd_t)resolve_public_sym("/system/lib64/libz.so", "inflateEnd");
        bool ok = false;
        if (p_init2 && p_inf && p_end) {
            struct MiniZStream zs;
            memset(&zs, 0, sizeof(zs));
            zs.next_in = cbuf;
            zs.avail_in = hit->comp_size;
            zs.next_out = ubuf;
            zs.avail_out = hit->uncomp_size;
            if (p_init2(&zs, -15, "1.2.11", (int)sizeof(zs)) == 0) {
                int rc = p_inf(&zs, 4 /* Z_FINISH */);
                ok = (rc == 1 /* Z_STREAM_END */) && zs.total_out > 0;
                p_end(&zs);
            }
        }
        free(cbuf);
        if (!ok) {
            free(ubuf);
            return NULL;
        }
        *out_len = hit->uncomp_size;
        return ubuf;
    }
    return NULL;
}

static bool try_load_theme_zip_single_locked(int fd, const char *name, uint8_t *canvas_96) {
    if (!is_safe_icon_filename(name)) return false;
    static const char *const kPrefixes[] = {
        "res/drawable-xxxhdpi/",
        "res/drawable-xxhdpi/",
        "res/drawable-xhdpi/",
        ""
    };
    char key[256];
    for (size_t i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); i++) {
        int n = snprintf(key, sizeof(key), "%s%s.png", kPrefixes[i], name);
        if (n <= 0 || (size_t)n >= sizeof(key)) continue;
        size_t fsz = 0;
        uint8_t *fbuf = theme_zip_read_entry_locked(fd, key, &fsz);
        if (fbuf == NULL) continue;
        uint8_t *rgba = NULL;
        int sw = 0, sh = 0;
        bool ok = false;
        if (decode_bytes_to_rgba(fbuf, fsz, &rgba, &sw, &sh)) {
            blit_rgba_into_rect(canvas_96, rgba, sw, sh,
                                0.0f, 0.0f, (float)ICON_OUT_SIZE, (float)ICON_OUT_SIZE, false);
            free(rgba);
            ok = true;
        }
        free(fbuf);
        if (ok) return true;
    }
    return false;
}

static bool try_load_theme_zip_layered_locked(int fd, const char *name, uint8_t *canvas_96) {
    if (!is_safe_icon_filename(name)) return false;
    static const char *const kPrefixes[] = {
        "res/drawable-xxxhdpi/",
        "res/drawable-xxhdpi/",
        "res/drawable-xhdpi/"
    };
    char key[256];
    for (size_t i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); i++) {
        bool any = false;
        for (int layer = 0; layer < 4; layer++) {
            int n = snprintf(key, sizeof(key), "%s%s/%d.png", kPrefixes[i], name, layer);
            if (n <= 0 || (size_t)n >= sizeof(key)) break;
            size_t fsz = 0;
            uint8_t *fbuf = theme_zip_read_entry_locked(fd, key, &fsz);
            if (fbuf == NULL) break;
            uint8_t *rgba = NULL;
            int sw = 0, sh = 0;
            if (decode_bytes_to_rgba(fbuf, fsz, &rgba, &sw, &sh)) {
                blit_rgba_into_rect(canvas_96, rgba, sw, sh,
                                    0.0f, 0.0f, (float)ICON_OUT_SIZE, (float)ICON_OUT_SIZE, any);
                free(rgba);
                any = true;
            }
            free(fbuf);
        }
        if (any) return true;
    }
    return false;
}

static bool try_load_active_theme_icon(const char *pkg, const char *cls, uint8_t *canvas_96) {
    static pthread_mutex_t s_theme_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&s_theme_lock);
    if (!theme_zip_refresh_locked()) {
        pthread_mutex_unlock(&s_theme_lock);
        return false;
    }
    int fd = open(MIUI_ACTIVE_THEME_ICONS_ZIP, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        pthread_mutex_unlock(&s_theme_lock);
        return false;
    }
    bool ok = false;
    if (cls != NULL && cls[0] != '\0') {
        ok = try_load_theme_zip_single_locked(fd, cls, canvas_96) ||
             try_load_theme_zip_layered_locked(fd, cls, canvas_96);
    }
    if (!ok && pkg != NULL && pkg[0] != '\0') {
        ok = try_load_theme_zip_single_locked(fd, pkg, canvas_96) ||
             try_load_theme_zip_layered_locked(fd, pkg, canvas_96);
    }
    close(fd);
    pthread_mutex_unlock(&s_theme_lock);
    return ok;
}

/* ---------------- Pure-C Raw Binary AXML Reader & Vector/Shape Renderer ---------------- */

#define ICON_MAX_XML_BYTES (512u * 1024u)
#define AXML_CHUNK_STRING_POOL 0x0001u
#define AXML_CHUNK_START_ELEMENT 0x0102u
#define AXML_CHUNK_END_ELEMENT 0x0103u

#define AXML_TYPE_REFERENCE 0x01u
#define AXML_TYPE_STRING 0x03u
#define AXML_TYPE_FLOAT 0x04u
#define AXML_TYPE_DIMENSION 0x05u
#define AXML_TYPE_FRACTION 0x06u
#define AXML_TYPE_INT_DEC 0x10u
#define AXML_TYPE_INT_HEX 0x11u
#define AXML_TYPE_INT_COLOR_ARGB8 0x1cu
#define AXML_TYPE_INT_COLOR_RGB8 0x1du
#define AXML_TYPE_INT_COLOR_ARGB4 0x1eu
#define AXML_TYPE_INT_COLOR_RGB4 0x1fu

static inline uint16_t axml_rd_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t axml_rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int32_t axml_rd_i32(const uint8_t *p) {
    return (int32_t)axml_rd_u32(p);
}



struct AxmlDoc {
    const uint8_t *buf;
    size_t len;
    uint32_t str_cnt;
    bool is_utf8;
    const uint8_t *offsets;
    const uint8_t *str_base;
    const uint8_t *pool_end;
};

struct AxmlAttr {
    int32_t name_idx;
    int32_t raw_idx;
    uint8_t type;
    uint32_t data;
};

static bool axml_init(struct AxmlDoc *doc, const uint8_t *buf, size_t len) {
    memset(doc, 0, sizeof(*doc));
    if (buf == NULL || len < 8) {
        return false;
    }
    if (axml_rd_u16(buf) != 0x0003u || axml_rd_u16(buf + 2) < 8) {
        return false;
    }
    uint32_t total = axml_rd_u32(buf + 4);
    if (total >= 8 && total < len) {
        len = (size_t)total;
    }
    doc->buf = buf;
    doc->len = len;

    size_t pos = axml_rd_u16(buf + 2);
    while (pos + 8 <= len) {
        uint16_t ctype = axml_rd_u16(buf + pos);
        uint16_t chdr = axml_rd_u16(buf + pos + 2);
        uint32_t csz = axml_rd_u32(buf + pos + 4);
        if (csz < 8 || chdr < 8 || chdr > csz || (size_t)csz > len - pos) {
            break;
        }
        if (ctype == AXML_CHUNK_STRING_POOL && chdr >= 28 && csz >= 28) {
            uint32_t scnt = axml_rd_u32(buf + pos + 8);
            uint32_t flags = axml_rd_u32(buf + pos + 16);
            uint32_t soff = axml_rd_u32(buf + pos + 20);
            if ((uint64_t)chdr + (uint64_t)scnt * 4u <= (uint64_t)csz && soff <= csz) {
                doc->str_cnt = scnt;
                doc->is_utf8 = (flags & (1u << 8)) != 0;
                doc->offsets = buf + pos + chdr;
                doc->str_base = buf + pos + soff;
                doc->pool_end = buf + pos + csz;
                break;
            }
        }
        pos += csz;
    }
    return doc->str_cnt > 0 && doc->offsets != NULL;
}

static bool axml_get_str_span(const struct AxmlDoc *doc,
                              int32_t idx,
                              const uint8_t **out_ptr,
                              size_t *out_units,
                              bool *out_utf8) {
    if (doc == NULL || idx < 0 || (uint32_t)idx >= doc->str_cnt ||
        doc->offsets == NULL || doc->str_base == NULL || doc->pool_end == NULL) {
        return false;
    }
    uint32_t off = axml_rd_u32(doc->offsets + (size_t)idx * 4u);
    if ((size_t)off >= (size_t)(doc->pool_end - doc->str_base)) {
        return false;
    }
    const uint8_t *sp = doc->str_base + off;
    if (doc->is_utf8) {
        /* skip UTF-16 length (1 or 2 bytes) */
        if (sp >= doc->pool_end) {
            return false;
        }
        if ((*sp & 0x80u) != 0) {
            sp += 2;
        } else {
            sp += 1;
        }
        if (sp >= doc->pool_end) {
            return false;
        }
        size_t blen = *sp++;
        if ((blen & 0x80u) != 0) {
            if (sp >= doc->pool_end) {
                return false;
            }
            blen = ((blen & 0x7Fu) << 8) | *sp++;
        }
        if (blen > (size_t)(doc->pool_end - sp)) {
            return false;
        }
        *out_ptr = sp;
        *out_units = blen;
        *out_utf8 = true;
        return true;
    } else {
        if ((size_t)(doc->pool_end - sp) < 2) {
            return false;
        }
        size_t ulen = axml_rd_u16(sp);
        sp += 2;
        if ((ulen & 0x8000u) != 0) {
            if ((size_t)(doc->pool_end - sp) < 2) {
                return false;
            }
            ulen = ((ulen & 0x7FFFu) << 16) | axml_rd_u16(sp);
            sp += 2;
        }
        if (ulen > (size_t)(doc->pool_end - sp) / 2u) {
            return false;
        }
        *out_ptr = sp;
        *out_units = ulen;
        *out_utf8 = false;
        return true;
    }
}

static bool axml_str_eq(const struct AxmlDoc *doc, int32_t idx, const char *cstr) {
    const uint8_t *p = NULL;
    size_t units = 0;
    bool utf8 = false;
    if (!axml_get_str_span(doc, idx, &p, &units, &utf8) || cstr == NULL) {
        return false;
    }
    size_t clen = strlen(cstr);
    if (utf8) {
        return units == clen && memcmp(p, cstr, clen) == 0;
    }
    if (units != clen) {
        return false;
    }
    for (size_t i = 0; i < clen; i++) {
        uint16_t ch = axml_rd_u16(p + i * 2u);
        if (ch != (uint8_t)cstr[i]) {
            return false;
        }
    }
    return true;
}

static bool axml_str_ends_with(const struct AxmlDoc *doc, int32_t idx, const char *suffix) {
    const uint8_t *p = NULL;
    size_t units = 0;
    bool utf8 = false;
    if (!axml_get_str_span(doc, idx, &p, &units, &utf8) || suffix == NULL) {
        return false;
    }
    size_t slen = strlen(suffix);
    if (units < slen) {
        return false;
    }
    if (utf8) {
        return memcmp(p + (units - slen), suffix, slen) == 0;
    }
    size_t base = units - slen;
    for (size_t i = 0; i < slen; i++) {
        uint16_t ch = axml_rd_u16(p + (base + i) * 2u);
        if (ch != (uint8_t)suffix[i]) {
            return false;
        }
    }
    return true;
}

static bool axml_copy_str(const struct AxmlDoc *doc,
                          int32_t idx,
                          char **buf_io,
                          size_t *cap_io,
                          size_t *out_len) {
    const uint8_t *p = NULL;
    size_t units = 0;
    bool utf8 = false;
    if (!axml_get_str_span(doc, idx, &p, &units, &utf8) || buf_io == NULL || cap_io == NULL) {
        return false;
    }
    size_t need = (utf8 ? units : units * 3u) + 1u;
    if (need > 256u * 1024u) {
        return false;
    }
    if (*buf_io == NULL || *cap_io < need) {
        size_t new_cap = need < 256u ? 256u : need;
        char *grown = (char *)realloc(*buf_io, new_cap);
        if (grown == NULL) {
            return false;
        }
        *buf_io = grown;
        *cap_io = new_cap;
    }
    char *dst = *buf_io;
    size_t o = 0;
    if (utf8) {
        if (units > 0) {
            memcpy(dst, p, units);
            o = units;
        }
    } else {
        for (size_t i = 0; i < units; i++) {
            uint16_t ch = axml_rd_u16(p + i * 2u);
            if (ch < 0x80u) {
                dst[o++] = (char)ch;
            } else if (ch < 0x800u) {
                dst[o++] = (char)(0xC0u | (ch >> 6));
                dst[o++] = (char)(0x80u | (ch & 0x3Fu));
            } else {
                dst[o++] = (char)(0xE0u | (ch >> 12));
                dst[o++] = (char)(0x80u | ((ch >> 6) & 0x3Fu));
                dst[o++] = (char)(0x80u | (ch & 0x3Fu));
            }
        }
    }
    dst[o] = '\0';
    if (out_len != NULL) {
        *out_len = o;
    }
    return true;
}

static size_t axml_read_elem_attrs(const struct AxmlDoc *doc,
                                   size_t elem_pos,
                                   uint16_t chdr,
                                   uint32_t csz,
                                   struct AxmlAttr *out_attrs,
                                   size_t max_attrs) {
    if (csz < (uint32_t)chdr + 20u || chdr < 16) {
        return 0;
    }
    const uint8_t *base = doc->buf + elem_pos + 16;
    uint16_t attr_start = axml_rd_u16(base + 8);
    uint16_t attr_sz = axml_rd_u16(base + 10);
    uint16_t attr_cnt = axml_rd_u16(base + 12);
    if (attr_sz < 20u) {
        return 0;
    }
    size_t ap = elem_pos + 16 + attr_start;
    size_t end = elem_pos + csz;
    size_t n = 0;
    for (uint16_t i = 0; i < attr_cnt && n < max_attrs; i++) {
        if (ap + attr_sz > end) {
            break;
        }
        const uint8_t *a = doc->buf + ap;
        out_attrs[n].name_idx = axml_rd_i32(a + 4);
        out_attrs[n].raw_idx = axml_rd_i32(a + 8);
        out_attrs[n].type = a[15];
        out_attrs[n].data = axml_rd_u32(a + 16);
        n++;
        ap += attr_sz;
    }
    return n;
}

static size_t axml_find_matching_end(const struct AxmlDoc *doc,
                                     size_t start_elem_pos,
                                     size_t limit_end) {
    size_t pos = start_elem_pos;
    int depth = 0;
    while (pos + 8 <= limit_end) {
        uint16_t ctype = axml_rd_u16(doc->buf + pos);
        uint16_t chdr = axml_rd_u16(doc->buf + pos + 2);
        uint32_t csz = axml_rd_u32(doc->buf + pos + 4);
        if (csz < 8 || chdr < 8 || chdr > csz || (size_t)csz > limit_end - pos) {
            break;
        }
        if (ctype == AXML_CHUNK_START_ELEMENT) {
            depth++;
        } else if (ctype == AXML_CHUNK_END_ELEMENT) {
            depth--;
            if (depth == 0) {
                return pos + csz;
            }
        }
        pos += csz;
    }
    return limit_end;
}

static float axml_decode_complex(uint32_t data) {
    static const float kRadixMult[4] = {
        1.0f / 256.0f,
        1.0f / 32768.0f,
        1.0f / 8388608.0f,
        1.0f / 2147483648.0f,
    };
    int32_t mantissa = (int32_t)(data & ~0xFFu);
    return (float)mantissa * kRadixMult[(data >> 4) & 3u];
}

static float axml_attr_to_float(const struct AxmlDoc *doc,
                                const struct AxmlAttr *a,
                                float default_val) {
    if (a == NULL) {
        return default_val;
    }
    if (a->type == AXML_TYPE_FLOAT) {
        float fv;
        memcpy(&fv, &a->data, sizeof(fv));
        return fv;
    }
    if (a->type == AXML_TYPE_DIMENSION || a->type == AXML_TYPE_FRACTION) {
        return axml_decode_complex(a->data);
    }
    if (a->type == AXML_TYPE_INT_DEC || a->type == AXML_TYPE_INT_HEX) {
        return (float)(int32_t)a->data;
    }
    if (a->type == AXML_TYPE_STRING) {
        char *tmp = NULL;
        size_t cap = 0;
        float fv = default_val;
        if (axml_copy_str(doc, (int32_t)a->data, &tmp, &cap, NULL) && tmp != NULL) {
            char *endp = NULL;
            float parsed = strtof(tmp, &endp);
            if (endp != tmp) {
                fv = parsed;
            }
        }
        free(tmp);
        return fv;
    }
    return default_val;
}

static float axml_attr_to_inset_frac(const struct AxmlDoc *doc, const struct AxmlAttr *a) {
    if (a == NULL) {
        return 0.0f;
    }
    if (a->type == AXML_TYPE_FRACTION) {
        return my_clampf(axml_decode_complex(a->data), 0.0f, 0.45f);
    }
    if (a->type == AXML_TYPE_DIMENSION) {
        return my_clampf(axml_decode_complex(a->data) / 108.0f, 0.0f, 0.45f);
    }
    if (a->type == AXML_TYPE_FLOAT) {
        float fv;
        memcpy(&fv, &a->data, sizeof(fv));
        return my_clampf(fv, 0.0f, 0.45f);
    }
    (void)doc;
    return 0.0f;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static bool axml_parse_hex_color(const char *s, uint32_t *out_argb) {
    if (s == NULL || s[0] != '#') {
        return false;
    }
    size_t n = strlen(s + 1);
    uint32_t d[8];
    if (n != 3 && n != 4 && n != 6 && n != 8) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        int v = hex_nibble(s[1 + i]);
        if (v < 0) {
            return false;
        }
        d[i] = (uint32_t)v;
    }
    if (n == 3) {
        *out_argb = 0xFF000000u | (d[0] * 0x11u << 16) | (d[1] * 0x11u << 8) | (d[2] * 0x11u);
        return true;
    }
    if (n == 4) {
        *out_argb = (d[0] * 0x11u << 24) | (d[1] * 0x11u << 16) |
                    (d[2] * 0x11u << 8) | (d[3] * 0x11u);
        return true;
    }
    if (n == 6) {
        *out_argb = 0xFF000000u |
                    (((d[0] << 4) | d[1]) << 16) |
                    (((d[2] << 4) | d[3]) << 8) |
                    ((d[4] << 4) | d[5]);
        return true;
    }
    *out_argb = (((d[0] << 4) | d[1]) << 24) |
                (((d[2] << 4) | d[3]) << 16) |
                (((d[4] << 4) | d[5]) << 8) |
                ((d[6] << 4) | d[7]);
    return true;
}

static bool resolve_color_res_id(void *res, uint32_t res_id, uint32_t *out_argb) {
    if (res_id == 0) {
        return false;
    }
    if (res != NULL && g_icon_apis.res_get_color != NULL) {
        struct RResU32 cr = g_icon_apis.res_get_color(res, res_id, NULL);
        if (cr.tag == 0) {
            *out_argb = cr.val;
            return true;
        }
        struct RString err;
        memcpy(&err, cr.rest, sizeof(err));
        drop_rvec_like(&err, err.vtable);
    }
    if (res != NULL && g_icon_apis.res_get_csl != NULL &&
        g_icon_apis.csl_get_default_color != NULL && g_icon_apis.csl_drop != NULL) {
        struct RResPtr csr = g_icon_apis.res_get_csl(res, res_id, NULL);
        if (csr.tag == 0) {
            if (csr.u.ptr != NULL) {
                *out_argb = g_icon_apis.csl_get_default_color(csr.u.ptr);
                g_icon_apis.csl_drop(csr.u.ptr);
                return true;
            }
        } else {
            drop_rvec_like(&csr.u.err, csr.u.err.vtable);
        }
    }
    if (res != NULL && g_icon_apis.tier3_ready) {
        struct RResPtr dr = g_icon_apis.res_load_drawable(res, res_id);
        if (dr.tag == 0) {
            bool ok = false;
            if (dr.u.ptr != NULL) {
                if (!g_icon_apis.drawable_is_empty(dr.u.ptr) &&
                    g_icon_apis.drawable_is_color(dr.u.ptr)) {
                    uint64_t cv = g_icon_apis.drawable_color_value(dr.u.ptr);
                    if ((cv & 1u) == 0) {
                        *out_argb = (uint32_t)(cv >> 32);
                        ok = true;
                    }
                }
                g_icon_apis.drawable_drop(dr.u.ptr);
            }
            if (ok) {
                return true;
            }
        } else {
            drop_rvec_like(&dr.u.err, dr.u.err.vtable);
        }
    }
    if (res_id == 0x0106000bu) {
        *out_argb = 0xFFFFFFFFu;
        return true;
    }
    if (res_id == 0x0106000cu) {
        *out_argb = 0xFF000000u;
        return true;
    }
    if (res_id == 0x0106000du) {
        *out_argb = 0x00000000u;
        return true;
    }
    return false;
}

static bool axml_resolve_color(void *res,
                               const struct AxmlDoc *doc,
                               const struct AxmlAttr *a,
                               uint32_t *out_argb) {
    if (a == NULL) {
        return false;
    }
    if (a->type == AXML_TYPE_INT_COLOR_ARGB8 || a->type == AXML_TYPE_INT_COLOR_ARGB4) {
        *out_argb = a->data;
        return true;
    }
    if (a->type == AXML_TYPE_INT_COLOR_RGB8 || a->type == AXML_TYPE_INT_COLOR_RGB4) {
        *out_argb = a->data | 0xFF000000u;
        return true;
    }
    if (a->type == AXML_TYPE_REFERENCE && a->data != 0) {
        return resolve_color_res_id(res, a->data, out_argb);
    }
    if (a->type == AXML_TYPE_STRING) {
        char *tmp = NULL;
        size_t cap = 0;
        bool ok = false;
        if (axml_copy_str(doc, (int32_t)a->data, &tmp, &cap, NULL) && tmp != NULL) {
            ok = axml_parse_hex_color(tmp, out_argb);
        }
        free(tmp);
        return ok;
    }
    return false;
}

static uint32_t average_argb_pair(uint32_t c0, uint32_t c1) {
    uint32_t a = (((c0 >> 24) & 0xFFu) + ((c1 >> 24) & 0xFFu)) / 2u;
    uint32_t r = (((c0 >> 16) & 0xFFu) + ((c1 >> 16) & 0xFFu)) / 2u;
    uint32_t g = (((c0 >> 8) & 0xFFu) + ((c1 >> 8) & 0xFFu)) / 2u;
    uint32_t b = ((c0 & 0xFFu) + (c1 & 0xFFu)) / 2u;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* 2x3 Affine Matrix: x' = a*x + c*y + e, y' = b*x + d*y + f */
struct Mat2D {
    float a, b, c, d, e, f;
};

static struct Mat2D mat_mul(struct Mat2D m1, struct Mat2D m2) {
    struct Mat2D r;
    r.a = m1.a * m2.a + m1.c * m2.b;
    r.b = m1.b * m2.a + m1.d * m2.b;
    r.c = m1.a * m2.c + m1.c * m2.d;
    r.d = m1.b * m2.c + m1.d * m2.d;
    r.e = m1.a * m2.e + m1.c * m2.f + m1.e;
    r.f = m1.b * m2.e + m1.d * m2.f + m1.f;
    return r;
}

static struct Mat2D mat_translate(float tx, float ty) {
    struct Mat2D m = {1.0f, 0.0f, 0.0f, 1.0f, tx, ty};
    return m;
}

static struct Mat2D mat_scale(float sx, float sy) {
    struct Mat2D m = {sx, 0.0f, 0.0f, sy, 0.0f, 0.0f};
    return m;
}

static struct Mat2D mat_rotate_deg(float deg) {
    float rad = deg * (float)(MY_PI / 180.0);
    float co = my_cosf(rad);
    float si = my_sinf(rad);
    struct Mat2D m = {co, si, -si, co, 0.0f, 0.0f};
    return m;
}

static void mat_apply(struct Mat2D m, float x, float y, float *ox, float *oy) {
    *ox = m.a * x + m.c * y + m.e;
    *oy = m.b * x + m.d * y + m.f;
}

/* ---------------- SVG pathData Parser (Transformed) ---------------- */

static void svg_skip_ws_comma(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') {
        p++;
    }
    *pp = p;
}

static bool svg_is_cmd(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static bool svg_parse_float(const char **pp, float *out) {
    svg_skip_ws_comma(pp);
    const char *p = *pp;
    if (*p == '\0' || svg_is_cmd(*p)) {
        return false;
    }
    char *endp = NULL;
    float v = strtof(p, &endp);
    if (endp == p) {
        return false;
    }
    *out = v;
    *pp = endp;
    return true;
}

static bool svg_parse_flag(const char **pp, int *out) {
    svg_skip_ws_comma(pp);
    const char *p = *pp;
    if (*p == '0' || *p == '1') {
        *out = *p - '0';
        *pp = p + 1;
        return true;
    }
    return false;
}

static void emit_arc_as_cubics(void *path,
                               struct Mat2D m,
                               float x1,
                               float y1,
                               float rx,
                               float ry,
                               float x_rot_deg,
                               int large_arc,
                               int sweep,
                               float x2,
                               float y2) {
    if (rx == 0.0f || ry == 0.0f || (x1 == x2 && y1 == y2)) {
        float tx, ty;
        mat_apply(m, x2, y2, &tx, &ty);
        g_icon_apis.path_line_to(path, tx, ty);
        return;
    }
    rx = my_fabsf(rx);
    ry = my_fabsf(ry);
    float phi = x_rot_deg * (float)(MY_PI / 180.0);
    float cos_p = my_cosf(phi);
    float sin_p = my_sinf(phi);

    float dx2 = (x1 - x2) * 0.5f;
    float dy2 = (y1 - y2) * 0.5f;
    float x1p = cos_p * dx2 + sin_p * dy2;
    float y1p = -sin_p * dx2 + cos_p * dy2;

    float rx2 = rx * rx;
    float ry2 = ry * ry;
    float x1p2 = x1p * x1p;
    float y1p2 = y1p * y1p;

    float lam = x1p2 / rx2 + y1p2 / ry2;
    if (lam > 1.0f) {
        float s = my_sqrtf(lam);
        rx *= s;
        ry *= s;
        rx2 = rx * rx;
        ry2 = ry * ry;
    }

    float num = rx2 * ry2 - rx2 * y1p2 - ry2 * x1p2;
    float den = rx2 * y1p2 + ry2 * x1p2;
    if (num < 0.0f) {
        num = 0.0f;
    }
    float root = den > 0.0f ? my_sqrtf(num / den) : 0.0f;
    if ((large_arc != 0) == (sweep != 0)) {
        root = -root;
    }
    float cxp = root * (rx * y1p / ry);
    float cyp = root * (-ry * x1p / rx);

    float cx = cos_p * cxp - sin_p * cyp + (x1 + x2) * 0.5f;
    float cy = sin_p * cxp + cos_p * cyp + (y1 + y2) * 0.5f;

    float ux = (x1p - cxp) / rx;
    float uy = (y1p - cyp) / ry;
    float vx = (-x1p - cxp) / rx;
    float vy = (-y1p - cyp) / ry;

    float ulen = my_sqrtf(ux * ux + uy * uy);
    float vlen = my_sqrtf(vx * vx + vy * vy);
    if (ulen <= 1e-6f || vlen <= 1e-6f) {
        float tx, ty;
        mat_apply(m, x2, y2, &tx, &ty);
        g_icon_apis.path_line_to(path, tx, ty);
        return;
    }

    float th1 = my_atan2f(uy, ux);
    float cos_d = my_clampf((ux * vx + uy * vy) / (ulen * vlen), -1.0f, 1.0f);
    float dth = my_acosf(cos_d);
    if ((ux * vy - uy * vx) < 0.0f) {
        dth = -dth;
    }
    if (sweep == 0 && dth > 0.0f) {
        dth -= (float)MY_TWO_PI;
    } else if (sweep != 0 && dth < 0.0f) {
        dth += (float)MY_TWO_PI;
    }

    int segs = (int)(my_fabsf(dth) / (float)MY_HALF_PI) + 1;
    if (segs > 8) {
        segs = 8;
    }
    float step = dth / (float)segs;
    float k_sin = my_sinf(step * 0.5f);
    float k_cos = my_cosf(step * 0.5f);
    float alpha = (k_cos > -0.9999f && (1.0f + k_cos) > 1e-6f)
                      ? (4.0f / 3.0f) * (k_sin / (1.0f + k_cos))
                      : 0.0f;

    float t = th1;
    for (int i = 0; i < segs; i++) {
        float t_next = t + step;
        float ct = my_cosf(t), st = my_sinf(t);
        float cn = my_cosf(t_next), sn = my_sinf(t_next);

        float ep1x = ct - alpha * st;
        float ep1y = st + alpha * ct;
        float ep2x = cn + alpha * sn;
        float ep2y = sn - alpha * cn;

        float p1x = cx + cos_p * (rx * ep1x) - sin_p * (ry * ep1y);
        float p1y = cy + sin_p * (rx * ep1x) + cos_p * (ry * ep1y);
        float p2x = cx + cos_p * (rx * ep2x) - sin_p * (ry * ep2y);
        float p2y = cy + sin_p * (rx * ep2x) + cos_p * (ry * ep2y);
        float p3x = (i == segs - 1) ? x2 : (cx + cos_p * (rx * cn) - sin_p * (ry * sn));
        float p3y = (i == segs - 1) ? y2 : (cy + sin_p * (rx * cn) + cos_p * (ry * sn));

        float tp1x, tp1y, tp2x, tp2y, tp3x, tp3y;
        mat_apply(m, p1x, p1y, &tp1x, &tp1y);
        mat_apply(m, p2x, p2y, &tp2x, &tp2y);
        mat_apply(m, p3x, p3y, &tp3x, &tp3y);
        g_icon_apis.path_cubic_to(path, tp1x, tp1y, tp2x, tp2y, tp3x, tp3y);
        t = t_next;
    }
}

static bool emit_svg_path_transformed(void *path, struct Mat2D m, const char *d) {
    if (path == NULL || d == NULL) {
        return false;
    }
    const char *p = d;
    char cmd = 0;
    char prev_cmd = 0;
    float cx = 0.0f, cy = 0.0f;
    float sx = 0.0f, sy = 0.0f;
    float last_ctrl_x = 0.0f, last_ctrl_y = 0.0f;
    bool emitted = false;
    int guard = 0;

    while (guard++ < 8192) {
        svg_skip_ws_comma(&p);
        if (*p == '\0') {
            break;
        }
        if (svg_is_cmd(*p)) {
            cmd = *p++;
        } else if (cmd == 0) {
            break;
        }
        bool rel = (cmd >= 'a' && cmd <= 'z');
        char ucmd = rel ? (char)(cmd - 'a' + 'A') : cmd;

        if (ucmd == 'Z') {
            g_icon_apis.path_close(path);
            cx = sx;
            cy = sy;
            last_ctrl_x = cx;
            last_ctrl_y = cy;
            prev_cmd = 'Z';
            cmd = 0;
            emitted = true;
            continue;
        }

        if (ucmd == 'M') {
            float x, y;
            if (!svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            cx = rel ? cx + x : x;
            cy = rel ? cy + y : y;
            sx = cx;
            sy = cy;
            float tx, ty;
            mat_apply(m, cx, cy, &tx, &ty);
            g_icon_apis.path_move_to(path, tx, ty);
            last_ctrl_x = cx;
            last_ctrl_y = cy;
            prev_cmd = 'M';
            cmd = rel ? 'l' : 'L';
            emitted = true;
        } else if (ucmd == 'L') {
            float x, y;
            if (!svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            cx = rel ? cx + x : x;
            cy = rel ? cy + y : y;
            float tx, ty;
            mat_apply(m, cx, cy, &tx, &ty);
            g_icon_apis.path_line_to(path, tx, ty);
            last_ctrl_x = cx;
            last_ctrl_y = cy;
            prev_cmd = 'L';
            emitted = true;
        } else if (ucmd == 'H') {
            float x;
            if (!svg_parse_float(&p, &x)) {
                break;
            }
            cx = rel ? cx + x : x;
            float tx, ty;
            mat_apply(m, cx, cy, &tx, &ty);
            g_icon_apis.path_line_to(path, tx, ty);
            last_ctrl_x = cx;
            last_ctrl_y = cy;
            prev_cmd = 'H';
            emitted = true;
        } else if (ucmd == 'V') {
            float y;
            if (!svg_parse_float(&p, &y)) {
                break;
            }
            cy = rel ? cy + y : y;
            float tx, ty;
            mat_apply(m, cx, cy, &tx, &ty);
            g_icon_apis.path_line_to(path, tx, ty);
            last_ctrl_x = cx;
            last_ctrl_y = cy;
            prev_cmd = 'V';
            emitted = true;
        } else if (ucmd == 'C') {
            float x1, y1, x2, y2, x, y;
            if (!svg_parse_float(&p, &x1) || !svg_parse_float(&p, &y1) ||
                !svg_parse_float(&p, &x2) || !svg_parse_float(&p, &y2) ||
                !svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            if (rel) {
                x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy;
            }
            float t1x, t1y, t2x, t2y, tx, ty;
            mat_apply(m, x1, y1, &t1x, &t1y);
            mat_apply(m, x2, y2, &t2x, &t2y);
            mat_apply(m, x, y, &tx, &ty);
            g_icon_apis.path_cubic_to(path, t1x, t1y, t2x, t2y, tx, ty);
            last_ctrl_x = x2;
            last_ctrl_y = y2;
            cx = x;
            cy = y;
            prev_cmd = 'C';
            emitted = true;
        } else if (ucmd == 'S') {
            float x2, y2, x, y;
            if (!svg_parse_float(&p, &x2) || !svg_parse_float(&p, &y2) ||
                !svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            float x1 = (prev_cmd == 'C' || prev_cmd == 'S') ? (2.0f * cx - last_ctrl_x) : cx;
            float y1 = (prev_cmd == 'C' || prev_cmd == 'S') ? (2.0f * cy - last_ctrl_y) : cy;
            if (rel) {
                x2 += cx; y2 += cy; x += cx; y += cy;
            }
            float t1x, t1y, t2x, t2y, tx, ty;
            mat_apply(m, x1, y1, &t1x, &t1y);
            mat_apply(m, x2, y2, &t2x, &t2y);
            mat_apply(m, x, y, &tx, &ty);
            g_icon_apis.path_cubic_to(path, t1x, t1y, t2x, t2y, tx, ty);
            last_ctrl_x = x2;
            last_ctrl_y = y2;
            cx = x;
            cy = y;
            prev_cmd = 'S';
            emitted = true;
        } else if (ucmd == 'Q') {
            float x1, y1, x, y;
            if (!svg_parse_float(&p, &x1) || !svg_parse_float(&p, &y1) ||
                !svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            if (rel) {
                x1 += cx; y1 += cy; x += cx; y += cy;
            }
            float t1x, t1y, tx, ty;
            mat_apply(m, x1, y1, &t1x, &t1y);
            mat_apply(m, x, y, &tx, &ty);
            g_icon_apis.path_quad_to(path, t1x, t1y, tx, ty);
            last_ctrl_x = x1;
            last_ctrl_y = y1;
            cx = x;
            cy = y;
            prev_cmd = 'Q';
            emitted = true;
        } else if (ucmd == 'T') {
            float x, y;
            if (!svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            float x1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? (2.0f * cx - last_ctrl_x) : cx;
            float y1 = (prev_cmd == 'Q' || prev_cmd == 'T') ? (2.0f * cy - last_ctrl_y) : cy;
            if (rel) {
                x += cx; y += cy;
            }
            float t1x, t1y, tx, ty;
            mat_apply(m, x1, y1, &t1x, &t1y);
            mat_apply(m, x, y, &tx, &ty);
            g_icon_apis.path_quad_to(path, t1x, t1y, tx, ty);
            last_ctrl_x = x1;
            last_ctrl_y = y1;
            cx = x;
            cy = y;
            prev_cmd = 'T';
            emitted = true;
        } else if (ucmd == 'A') {
            float rx, ry, x_rot, x, y;
            int large_arc = 0, sweep = 0;
            if (!svg_parse_float(&p, &rx) || !svg_parse_float(&p, &ry) ||
                !svg_parse_float(&p, &x_rot) ||
                !svg_parse_flag(&p, &large_arc) || !svg_parse_flag(&p, &sweep) ||
                !svg_parse_float(&p, &x) || !svg_parse_float(&p, &y)) {
                break;
            }
            if (rel) {
                x += cx;
                y += cy;
            }
            emit_arc_as_cubics(path, m, cx, cy, rx, ry, x_rot, large_arc, sweep, x, y);
            cx = x;
            cy = y;
            last_ctrl_x = cx;
            last_ctrl_y = cy;
            prev_cmd = 'A';
            emitted = true;
        } else {
            break;
        }
    }
    return emitted;
}

static bool buffer_has_nonzero_alpha(const uint8_t *rgba_96) {
    for (size_t i = 0; i < (size_t)ICON_OUT_SIZE * ICON_OUT_SIZE; i++) {
        if (rgba_96[i * 4 + 3] != 0) {
            return true;
        }
    }
    return false;
}

static void *create_cleared_raster_bitmap96(void) {
    struct RResPtr cr = g_icon_apis.bmp_create(ICON_OUT_SIZE,
                                               ICON_OUT_SIZE,
                                               BITMAP_CONFIG_ARGB_8888,
                                               BITMAP_DEFAULT_DENSITY,
                                               1);
    if (cr.tag != 0) {
        drop_rvec_like(&cr.u.err, cr.u.err.vtable);
        return NULL;
    }
    void *bmp = cr.u.ptr;
    if (bmp == NULL) {
        return NULL;
    }
    g_icon_apis.bmp_set_has_alpha(bmp, 1);
    g_icon_apis.bmp_set_premul(bmp, 1);
    uint8_t *zeros = (uint8_t *)calloc(1, (size_t)ICON_OUT_SIZE * ICON_OUT_SIZE * 4u);
    if (zeros != NULL) {
        g_icon_apis.bmp_copy_from_buf(bmp, zeros);
        free(zeros);
    }
    return bmp;
}

struct VectorPathState {
    bool active;
    char *path_data;
    size_t path_cap;
    bool has_data;
    bool has_fill;
    uint32_t fill_color;
    float fill_alpha;
    bool has_stroke;
    uint32_t stroke_color;
    float stroke_width;
    float stroke_alpha;
    struct Mat2D mat;
};

static void flush_vector_path(void *canvas,
                              void *paint,
                              struct VectorPathState *ps,
                              float vec_alpha,
                              bool *any_drawn) {
    if (!ps->active) {
        return;
    }
    ps->active = false;
    if (!ps->has_data || ps->path_data == NULL || ps->path_data[0] == '\0') {
        return;
    }
    bool do_fill = ps->has_fill && ((ps->fill_color >> 24) > 0);
    bool do_stroke = ps->has_stroke && ps->stroke_width > 0.0f && ((ps->stroke_color >> 24) > 0);
    if (!do_fill && !do_stroke) {
        return;
    }

    void *path = g_icon_apis.path_new();
    if (path == NULL) {
        return;
    }
    if (emit_svg_path_transformed(path, ps->mat, ps->path_data)) {
        if (do_fill) {
            int32_t a = (int32_t)((float)((ps->fill_color >> 24) & 0xFFu) *
                                  ps->fill_alpha * vec_alpha + 0.5f);
            a = a < 0 ? 0 : (a > 255 ? 255 : a);
            if (a > 0) {
                my_paint_set_style(paint, PAINT_STYLE_FILL);
                g_icon_apis.paint_set_color(paint, ps->fill_color | 0xFF000000u);
                g_icon_apis.paint_set_alpha(paint, a);
                g_icon_apis.canvas_draw_path(canvas, path, paint);
                *any_drawn = true;
            }
        }
        if (do_stroke) {
            int32_t a = (int32_t)((float)((ps->stroke_color >> 24) & 0xFFu) *
                                  ps->stroke_alpha * vec_alpha + 0.5f);
            a = a < 0 ? 0 : (a > 255 ? 255 : a);
            float det = my_fabsf(ps->mat.a * ps->mat.d - ps->mat.b * ps->mat.c);
            float sc = my_sqrtf(det);
            float sw = ps->stroke_width * sc;
            if (a > 0 && sw > 0.0f) {
                my_paint_set_style(paint, PAINT_STYLE_STROKE);
                g_icon_apis.paint_set_stroke_width(paint, sw);
                g_icon_apis.paint_set_color(paint, ps->stroke_color | 0xFF000000u);
                g_icon_apis.paint_set_alpha(paint, a);
                g_icon_apis.canvas_draw_path(canvas, path, paint);
                *any_drawn = true;
            }
        }
    }
    g_icon_apis.path_drop(path);
}

static bool render_vector_xml_range(void *res,
                                    const struct AxmlDoc *doc,
                                    size_t start_pos,
                                    size_t end_pos,
                                    uint8_t *canvas_96,
                                    float dst_x,
                                    float dst_y,
                                    float dst_w,
                                    float dst_h) {
    if (!g_icon_apis.canvas_raster_ready || doc == NULL || start_pos >= end_pos) {
        return false;
    }

    uint16_t root_chdr = axml_rd_u16(doc->buf + start_pos + 2);
    uint32_t root_csz = axml_rd_u32(doc->buf + start_pos + 4);
    struct AxmlAttr rattrs[24];
    size_t rattr_n = axml_read_elem_attrs(doc, start_pos, root_chdr, root_csz, rattrs, 24);
    float vw = 0.0f, vh = 0.0f, vec_alpha = 1.0f;
    for (size_t i = 0; i < rattr_n; i++) {
        if (axml_str_eq(doc, rattrs[i].name_idx, "viewportWidth")) {
            vw = axml_attr_to_float(doc, &rattrs[i], 0.0f);
        } else if (axml_str_eq(doc, rattrs[i].name_idx, "viewportHeight")) {
            vh = axml_attr_to_float(doc, &rattrs[i], 0.0f);
        } else if (axml_str_eq(doc, rattrs[i].name_idx, "width") && vw <= 0.0f) {
            vw = axml_attr_to_float(doc, &rattrs[i], 0.0f);
        } else if (axml_str_eq(doc, rattrs[i].name_idx, "height") && vh <= 0.0f) {
            vh = axml_attr_to_float(doc, &rattrs[i], 0.0f);
        } else if (axml_str_eq(doc, rattrs[i].name_idx, "alpha")) {
            vec_alpha = my_clampf(axml_attr_to_float(doc, &rattrs[i], 1.0f), 0.0f, 1.0f);
        }
    }
    if (vw <= 0.0f || vh <= 0.0f) {
        vw = 108.0f;
        vh = 108.0f;
    }

    void *tmp_bmp = create_cleared_raster_bitmap96();
    if (tmp_bmp == NULL) {
        return false;
    }
    void *canvas = g_icon_apis.canvas_init_raster(tmp_bmp);
    void *paint = g_icon_apis.paint_init();
    if (canvas == NULL || paint == NULL) {
        if (paint != NULL) {
            g_icon_apis.paint_drop(paint);
        }
        if (canvas != NULL) {
            g_icon_apis.canvas_drop(canvas);
        }
        g_icon_apis.bmp_destruct(tmp_bmp);
        return false;
    }
    g_icon_apis.paint_set_anti_alias(paint, 1);

    struct Mat2D mat_stack[18];
    int mat_sp = 0;
    mat_stack[0].a = dst_w / vw;
    mat_stack[0].b = 0.0f;
    mat_stack[0].c = 0.0f;
    mat_stack[0].d = dst_h / vh;
    mat_stack[0].e = dst_x;
    mat_stack[0].f = dst_y;

    struct VectorPathState ps;
    memset(&ps, 0, sizeof(ps));

    int aapt_target = 0; /* 1=fillColor, 2=strokeColor */
    int aapt_depth = 0;
    bool grad_has_start = false, grad_has_center = false, grad_has_end = false;
    uint32_t grad_start = 0, grad_center = 0, grad_end = 0;
    uint32_t item_sum_a = 0, item_sum_r = 0, item_sum_g = 0, item_sum_b = 0, item_cnt = 0;

    bool any_drawn = false;
    int group_overflow = 0;
    size_t pos = start_pos + root_csz;

    while (pos + 8 <= end_pos) {
        uint16_t ctype = axml_rd_u16(doc->buf + pos);
        uint16_t chdr = axml_rd_u16(doc->buf + pos + 2);
        uint32_t csz = axml_rd_u32(doc->buf + pos + 4);
        if (csz < 8 || chdr < 8 || chdr > csz || (size_t)csz > end_pos - pos) {
            break;
        }
        if (ctype == AXML_CHUNK_START_ELEMENT && chdr >= 16 && csz >= 24) {
            int32_t name_idx = axml_rd_i32(doc->buf + pos + 20);
            struct AxmlAttr attrs[24];
            size_t attr_n = axml_read_elem_attrs(doc, pos, chdr, csz, attrs, 24);

            if (aapt_target != 0) {
                aapt_depth++;
                if (axml_str_eq(doc, name_idx, "gradient")) {
                    for (size_t i = 0; i < attr_n; i++) {
                        uint32_t col = 0;
                        if (axml_str_eq(doc, attrs[i].name_idx, "startColor") &&
                            axml_resolve_color(res, doc, &attrs[i], &col)) {
                            grad_start = col; grad_has_start = true;
                        } else if (axml_str_eq(doc, attrs[i].name_idx, "centerColor") &&
                                   axml_resolve_color(res, doc, &attrs[i], &col)) {
                            grad_center = col; grad_has_center = true;
                        } else if (axml_str_eq(doc, attrs[i].name_idx, "endColor") &&
                                   axml_resolve_color(res, doc, &attrs[i], &col)) {
                            grad_end = col; grad_has_end = true;
                        }
                    }
                } else if (axml_str_eq(doc, name_idx, "item")) {
                    for (size_t i = 0; i < attr_n; i++) {
                        uint32_t col = 0;
                        if (axml_str_eq(doc, attrs[i].name_idx, "color") &&
                            axml_resolve_color(res, doc, &attrs[i], &col)) {
                            item_sum_a += (col >> 24) & 0xFFu;
                            item_sum_r += (col >> 16) & 0xFFu;
                            item_sum_g += (col >> 8) & 0xFFu;
                            item_sum_b += col & 0xFFu;
                            item_cnt++;
                        }
                    }
                }
            } else if (axml_str_eq(doc, name_idx, "group")) {
                float px = 0.0f, py = 0.0f, tx = 0.0f, ty = 0.0f;
                float sx = 1.0f, sy = 1.0f, rot = 0.0f;
                for (size_t i = 0; i < attr_n; i++) {
                    if (axml_str_eq(doc, attrs[i].name_idx, "pivotX")) {
                        px = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "pivotY")) {
                        py = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "translateX")) {
                        tx = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "translateY")) {
                        ty = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "scaleX")) {
                        sx = axml_attr_to_float(doc, &attrs[i], 1.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "scaleY")) {
                        sy = axml_attr_to_float(doc, &attrs[i], 1.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "rotation")) {
                        rot = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    }
                }
                if (mat_sp < 16) {
                    struct Mat2D gm = mat_translate(px + tx, py + ty);
                    if (rot != 0.0f) {
                        gm = mat_mul(gm, mat_rotate_deg(rot));
                    }
                    if (sx != 1.0f || sy != 1.0f) {
                        gm = mat_mul(gm, mat_scale(sx, sy));
                    }
                    if (px != 0.0f || py != 0.0f) {
                        gm = mat_mul(gm, mat_translate(-px, -py));
                    }
                    mat_stack[mat_sp + 1] = mat_mul(mat_stack[mat_sp], gm);
                    mat_sp++;
                } else {
                    group_overflow++;
                }
            } else if (axml_str_eq(doc, name_idx, "path")) {
                flush_vector_path(canvas, paint, &ps, vec_alpha, &any_drawn);
                ps.active = true;
                ps.has_data = false;
                ps.has_fill = false;
                ps.fill_color = 0;
                ps.fill_alpha = 1.0f;
                ps.has_stroke = false;
                ps.stroke_color = 0;
                ps.stroke_width = 0.0f;
                ps.stroke_alpha = 1.0f;
                ps.mat = mat_stack[mat_sp];
                for (size_t i = 0; i < attr_n; i++) {
                    uint32_t col = 0;
                    if (axml_str_eq(doc, attrs[i].name_idx, "pathData") &&
                        attrs[i].type == AXML_TYPE_STRING) {
                        ps.has_data = axml_copy_str(doc, (int32_t)attrs[i].data,
                                                    &ps.path_data, &ps.path_cap, NULL);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "fillColor") &&
                               axml_resolve_color(res, doc, &attrs[i], &col)) {
                        ps.has_fill = true;
                        ps.fill_color = col;
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "fillAlpha")) {
                        ps.fill_alpha = my_clampf(axml_attr_to_float(doc, &attrs[i], 1.0f),
                                                  0.0f, 1.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "strokeColor") &&
                               axml_resolve_color(res, doc, &attrs[i], &col)) {
                        ps.has_stroke = true;
                        ps.stroke_color = col;
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "strokeWidth")) {
                        ps.stroke_width = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "strokeAlpha")) {
                        ps.stroke_alpha = my_clampf(axml_attr_to_float(doc, &attrs[i], 1.0f),
                                                    0.0f, 1.0f);
                    }
                }
            } else if (ps.active && axml_str_ends_with(doc, name_idx, "attr")) {
                for (size_t i = 0; i < attr_n; i++) {
                    if (axml_str_eq(doc, attrs[i].name_idx, "name") &&
                        attrs[i].type == AXML_TYPE_STRING) {
                        if (axml_str_ends_with(doc, (int32_t)attrs[i].data, "fillColor")) {
                            aapt_target = 1;
                        } else if (axml_str_ends_with(doc, (int32_t)attrs[i].data, "strokeColor")) {
                            aapt_target = 2;
                        }
                        if (aapt_target != 0) {
                            aapt_depth = 1;
                            grad_has_start = grad_has_center = grad_has_end = false;
                            item_sum_a = item_sum_r = item_sum_g = item_sum_b = item_cnt = 0;
                        }
                        break;
                    }
                }
            }
        } else if (ctype == AXML_CHUNK_END_ELEMENT && csz >= 24) {
            int32_t name_idx = axml_rd_i32(doc->buf + pos + 20);
            if (aapt_target != 0) {
                aapt_depth--;
                if (aapt_depth <= 0) {
                    bool have_col = false;
                    uint32_t col = 0;
                    if (grad_has_center) {
                        col = grad_center;
                        have_col = true;
                    } else if (grad_has_start && grad_has_end) {
                        col = average_argb_pair(grad_start, grad_end);
                        have_col = true;
                    } else if (grad_has_start) {
                        col = grad_start;
                        have_col = true;
                    } else if (grad_has_end) {
                        col = grad_end;
                        have_col = true;
                    } else if (item_cnt > 0) {
                        col = ((item_sum_a / item_cnt) << 24) |
                              ((item_sum_r / item_cnt) << 16) |
                              ((item_sum_g / item_cnt) << 8) |
                              (item_sum_b / item_cnt);
                        have_col = true;
                    }
                    if (have_col) {
                        if (aapt_target == 1) {
                            ps.has_fill = true;
                            ps.fill_color = col;
                        } else if (aapt_target == 2) {
                            ps.has_stroke = true;
                            ps.stroke_color = col;
                        }
                    }
                    aapt_target = 0;
                    aapt_depth = 0;
                }
            } else if (axml_str_eq(doc, name_idx, "path")) {
                flush_vector_path(canvas, paint, &ps, vec_alpha, &any_drawn);
            } else if (axml_str_eq(doc, name_idx, "group")) {
                if (group_overflow > 0) {
                    group_overflow--;
                } else if (mat_sp > 0) {
                    mat_sp--;
                }
            }
        }
        pos += csz;
    }

    flush_vector_path(canvas, paint, &ps, vec_alpha, &any_drawn);
    free(ps.path_data);

    g_icon_apis.paint_drop(paint);
    g_icon_apis.canvas_drop(canvas);

    bool ok = false;
    if (any_drawn) {
        uint8_t *tmp_rgba = NULL;
        int tw = 0, th = 0;
        if (extract_rgba_from_rust_bitmap(tmp_bmp, &tmp_rgba, &tw, &th)) {
            if (buffer_has_nonzero_alpha(tmp_rgba)) {
                blit_rgba_into_rect(canvas_96, tmp_rgba, tw, th,
                                    0.0f, 0.0f, (float)ICON_OUT_SIZE, (float)ICON_OUT_SIZE, true);
                ok = true;
            }
            free(tmp_rgba);
        }
    }
    g_icon_apis.bmp_destruct(tmp_bmp);
    return ok;
}

static bool render_shape_xml_range(void *res,
                                   const struct AxmlDoc *doc,
                                   size_t start_pos,
                                   size_t end_pos,
                                   uint8_t *canvas_96,
                                   float dst_x,
                                   float dst_y,
                                   float dst_w,
                                   float dst_h,
                                   uint32_t *out_fallback_color,
                                   bool is_fg) {
    if (!g_icon_apis.canvas_raster_ready || doc == NULL || start_pos >= end_pos) {
        return false;
    }

    uint16_t root_chdr = axml_rd_u16(doc->buf + start_pos + 2);
    uint32_t root_csz = axml_rd_u32(doc->buf + start_pos + 4);
    struct AxmlAttr rattrs[16];
    size_t rattr_n = axml_read_elem_attrs(doc, start_pos, root_chdr, root_csz, rattrs, 16);
    int shape_type = 0; /* 0=rectangle, 1=oval */
    for (size_t i = 0; i < rattr_n; i++) {
        if (axml_str_eq(doc, rattrs[i].name_idx, "shape")) {
            shape_type = (int)rattrs[i].data;
        }
    }

    bool has_fill = false, has_stroke = false;
    uint32_t fill_col = 0, stroke_col = 0;
    float corner_r = 0.0f, stroke_w = 0.0f;
    bool grad_has_start = false, grad_has_center = false, grad_has_end = false;
    uint32_t grad_start = 0, grad_center = 0, grad_end = 0;

    size_t pos = start_pos + root_csz;
    while (pos + 8 <= end_pos) {
        uint16_t ctype = axml_rd_u16(doc->buf + pos);
        uint16_t chdr = axml_rd_u16(doc->buf + pos + 2);
        uint32_t csz = axml_rd_u32(doc->buf + pos + 4);
        if (csz < 8 || chdr < 8 || chdr > csz || (size_t)csz > end_pos - pos) {
            break;
        }
        if (ctype == AXML_CHUNK_START_ELEMENT && chdr >= 16 && csz >= 24) {
            int32_t name_idx = axml_rd_i32(doc->buf + pos + 20);
            struct AxmlAttr attrs[16];
            size_t attr_n = axml_read_elem_attrs(doc, pos, chdr, csz, attrs, 16);
            if (axml_str_eq(doc, name_idx, "solid")) {
                for (size_t i = 0; i < attr_n; i++) {
                    if (axml_str_eq(doc, attrs[i].name_idx, "color") &&
                        axml_resolve_color(res, doc, &attrs[i], &fill_col)) {
                        has_fill = true;
                    }
                }
            } else if (axml_str_eq(doc, name_idx, "gradient")) {
                for (size_t i = 0; i < attr_n; i++) {
                    uint32_t col = 0;
                    if (axml_str_eq(doc, attrs[i].name_idx, "startColor") &&
                        axml_resolve_color(res, doc, &attrs[i], &col)) {
                        grad_start = col; grad_has_start = true;
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "centerColor") &&
                               axml_resolve_color(res, doc, &attrs[i], &col)) {
                        grad_center = col; grad_has_center = true;
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "endColor") &&
                               axml_resolve_color(res, doc, &attrs[i], &col)) {
                        grad_end = col; grad_has_end = true;
                    }
                }
            } else if (axml_str_eq(doc, name_idx, "corners")) {
                for (size_t i = 0; i < attr_n; i++) {
                    if (axml_str_eq(doc, attrs[i].name_idx, "radius")) {
                        corner_r = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    }
                }
            } else if (axml_str_eq(doc, name_idx, "stroke")) {
                for (size_t i = 0; i < attr_n; i++) {
                    if (axml_str_eq(doc, attrs[i].name_idx, "color") &&
                        axml_resolve_color(res, doc, &attrs[i], &stroke_col)) {
                        has_stroke = true;
                    } else if (axml_str_eq(doc, attrs[i].name_idx, "width")) {
                        stroke_w = axml_attr_to_float(doc, &attrs[i], 0.0f);
                    }
                }
            }
        }
        pos += csz;
    }

    if (!has_fill) {
        if (grad_has_center) {
            fill_col = grad_center;
            has_fill = true;
        } else if (grad_has_start && grad_has_end) {
            fill_col = average_argb_pair(grad_start, grad_end);
            has_fill = true;
        } else if (grad_has_start) {
            fill_col = grad_start;
            has_fill = true;
        } else if (grad_has_end) {
            fill_col = grad_end;
            has_fill = true;
        }
    }
    if ((!has_fill || (fill_col >> 24) == 0) &&
        (!has_stroke || stroke_w <= 0.0f || (stroke_col >> 24) == 0)) {
        return false;
    }

    void *tmp_bmp = create_cleared_raster_bitmap96();
    if (tmp_bmp == NULL) {
        return false;
    }
    void *canvas = g_icon_apis.canvas_init_raster(tmp_bmp);
    void *paint = g_icon_apis.paint_init();
    if (canvas == NULL || paint == NULL) {
        if (paint != NULL) {
            g_icon_apis.paint_drop(paint);
        }
        if (canvas != NULL) {
            g_icon_apis.canvas_drop(canvas);
        }
        g_icon_apis.bmp_destruct(tmp_bmp);
        return false;
    }
    g_icon_apis.paint_set_anti_alias(paint, 1);

    float rx = shape_type == 1 ? dst_w * 0.5f : corner_r * (dst_w / 108.0f);
    float ry = shape_type == 1 ? dst_h * 0.5f : corner_r * (dst_h / 108.0f);
    if (has_fill && (fill_col >> 24) > 0) {
        if (!is_fg && out_fallback_color != NULL && *out_fallback_color == 0) {
            *out_fallback_color = fill_col | 0xFF000000u;
        }
        my_paint_set_style(paint, PAINT_STYLE_FILL);
        g_icon_apis.paint_set_color(paint, fill_col | 0xFF000000u);
        g_icon_apis.paint_set_alpha(paint, (int32_t)((fill_col >> 24) & 0xFFu));
        g_icon_apis.canvas_draw_round_rect(canvas, paint,
                                           dst_x, dst_y, dst_x + dst_w, dst_y + dst_h, rx, ry);
    }
    if (has_stroke && stroke_w > 0.0f && (stroke_col >> 24) > 0) {
        my_paint_set_style(paint, PAINT_STYLE_STROKE);
        g_icon_apis.paint_set_stroke_width(paint, stroke_w * (dst_w / 108.0f));
        g_icon_apis.paint_set_color(paint, stroke_col | 0xFF000000u);
        g_icon_apis.paint_set_alpha(paint, (int32_t)((stroke_col >> 24) & 0xFFu));
        g_icon_apis.canvas_draw_round_rect(canvas, paint,
                                           dst_x, dst_y, dst_x + dst_w, dst_y + dst_h, rx, ry);
    }

    g_icon_apis.paint_drop(paint);
    g_icon_apis.canvas_drop(canvas);

    bool ok = false;
    uint8_t *tmp_rgba = NULL;
    int tw = 0, th = 0;
    if (extract_rgba_from_rust_bitmap(tmp_bmp, &tmp_rgba, &tw, &th)) {
        if (buffer_has_nonzero_alpha(tmp_rgba)) {
            blit_rgba_into_rect(canvas_96, tmp_rgba, tw, th,
                                0.0f, 0.0f, (float)ICON_OUT_SIZE, (float)ICON_OUT_SIZE, true);
            ok = true;
        }
        free(tmp_rgba);
    }
    g_icon_apis.bmp_destruct(tmp_bmp);
    return ok;
}

static void apply_inset_box(float x, float y, float w, float h,
                            float il, float it, float ir, float ib,
                            float *ox, float *oy, float *ow, float *oh) {
    float nl = my_clampf(il, 0.0f, 0.45f);
    float nt = my_clampf(it, 0.0f, 0.45f);
    float nr = my_clampf(ir, 0.0f, 0.45f);
    float nb = my_clampf(ib, 0.0f, 0.45f);
    *ox = x + w * nl;
    *oy = y + h * nt;
    *ow = w * (1.0f - nl - nr);
    *oh = h * (1.0f - nt - nb);
}

static void parse_insets_from_attrs(const struct AxmlDoc *doc,
                                    const struct AxmlAttr *attrs,
                                    size_t attr_n,
                                    float *il,
                                    float *it,
                                    float *ir,
                                    float *ib) {
    for (size_t i = 0; i < attr_n; i++) {
        if (axml_str_eq(doc, attrs[i].name_idx, "inset")) {
            float v = axml_attr_to_inset_frac(doc, &attrs[i]);
            *il = *it = *ir = *ib = v;
        } else if (axml_str_eq(doc, attrs[i].name_idx, "insetLeft") ||
                   axml_str_eq(doc, attrs[i].name_idx, "left")) {
            *il = axml_attr_to_inset_frac(doc, &attrs[i]);
        } else if (axml_str_eq(doc, attrs[i].name_idx, "insetTop") ||
                   axml_str_eq(doc, attrs[i].name_idx, "top")) {
            *it = axml_attr_to_inset_frac(doc, &attrs[i]);
        } else if (axml_str_eq(doc, attrs[i].name_idx, "insetRight") ||
                   axml_str_eq(doc, attrs[i].name_idx, "right")) {
            *ir = axml_attr_to_inset_frac(doc, &attrs[i]);
        } else if (axml_str_eq(doc, attrs[i].name_idx, "insetBottom") ||
                   axml_str_eq(doc, attrs[i].name_idx, "bottom")) {
            *ib = axml_attr_to_inset_frac(doc, &attrs[i]);
        }
    }
}

static bool render_drawable_res_to_rgba96(void *res,
                                          uint32_t res_id,
                                          uint8_t *canvas_96,
                                          float dst_x,
                                          float dst_y,
                                          float dst_w,
                                          float dst_h,
                                          bool is_fg,
                                          int depth,
                                          uint32_t *out_fallback_color);

static bool render_xml_node_to_rgba96(void *res,
                                      const struct AxmlDoc *doc,
                                      size_t start_pos,
                                      size_t end_pos,
                                      uint8_t *canvas_96,
                                      float dst_x,
                                      float dst_y,
                                      float dst_w,
                                      float dst_h,
                                      bool is_fg,
                                      int depth,
                                      uint32_t *out_fallback_color) {
    if (doc == NULL || start_pos + 24 > end_pos) {
        return false;
    }
    uint16_t chdr = axml_rd_u16(doc->buf + start_pos + 2);
    uint32_t csz = axml_rd_u32(doc->buf + start_pos + 4);
    if (csz < 24 || chdr < 16 || (size_t)csz > end_pos - start_pos) {
        return false;
    }
    int32_t tag_idx = axml_rd_i32(doc->buf + start_pos + 20);
    struct AxmlAttr attrs[20];
    size_t attr_n = axml_read_elem_attrs(doc, start_pos, chdr, csz, attrs, 20);

    if (axml_str_eq(doc, tag_idx, "vector")) {
        return render_vector_xml_range(res, doc, start_pos, end_pos, canvas_96,
                                       dst_x, dst_y, dst_w, dst_h);
    }
    if (axml_str_eq(doc, tag_idx, "shape")) {
        return render_shape_xml_range(res, doc, start_pos, end_pos, canvas_96,
                                      dst_x, dst_y, dst_w, dst_h, out_fallback_color, is_fg);
    }
    if (axml_str_eq(doc, tag_idx, "color")) {
        for (size_t i = 0; i < attr_n; i++) {
            uint32_t col = 0;
            if (axml_str_eq(doc, attrs[i].name_idx, "color") &&
                axml_resolve_color(res, doc, &attrs[i], &col) && (col >> 24) > 0) {
                if (!is_fg && out_fallback_color != NULL && *out_fallback_color == 0) {
                    *out_fallback_color = col | 0xFF000000u;
                }
                fill_rect_rgba96(canvas_96, dst_x, dst_y, dst_w, dst_h, col, is_fg);
                return true;
            }
        }
        return false;
    }
    if (axml_str_eq(doc, tag_idx, "bitmap")) {
        for (size_t i = 0; i < attr_n; i++) {
            if (axml_str_eq(doc, attrs[i].name_idx, "src") &&
                attrs[i].type == AXML_TYPE_REFERENCE && attrs[i].data != 0) {
                return render_drawable_res_to_rgba96(res, attrs[i].data, canvas_96,
                                                     dst_x, dst_y, dst_w, dst_h,
                                                     is_fg, depth + 1, out_fallback_color);
            }
        }
        return false;
    }
    if (axml_str_eq(doc, tag_idx, "inset") || axml_str_eq(doc, tag_idx, "scale")) {
        float il = 0.0f, it = 0.0f, ir = 0.0f, ib = 0.0f;
        parse_insets_from_attrs(doc, attrs, attr_n, &il, &it, &ir, &ib);
        float nx, ny, nw, nh;
        apply_inset_box(dst_x, dst_y, dst_w, dst_h, il, it, ir, ib, &nx, &ny, &nw, &nh);
        for (size_t i = 0; i < attr_n; i++) {
            if (axml_str_eq(doc, attrs[i].name_idx, "drawable")) {
                if (attrs[i].type == AXML_TYPE_REFERENCE && attrs[i].data != 0) {
                    return render_drawable_res_to_rgba96(res, attrs[i].data, canvas_96,
                                                         nx, ny, nw, nh,
                                                         is_fg, depth + 1, out_fallback_color);
                }
                uint32_t col = 0;
                if (axml_resolve_color(res, doc, &attrs[i], &col) && (col >> 24) > 0) {
                    if (!is_fg && out_fallback_color != NULL && *out_fallback_color == 0) {
                        *out_fallback_color = col | 0xFF000000u;
                    }
                    fill_rect_rgba96(canvas_96, nx, ny, nw, nh, col, is_fg);
                    return true;
                }
            }
        }
        /* Inline child drawable */
        size_t pos = start_pos + csz;
        while (pos + 8 <= end_pos) {
            uint16_t ct = axml_rd_u16(doc->buf + pos);
            uint32_t cs = axml_rd_u32(doc->buf + pos + 4);
            if (cs < 8 || (size_t)cs > end_pos - pos) {
                break;
            }
            if (ct == AXML_CHUNK_START_ELEMENT) {
                size_t child_end = axml_find_matching_end(doc, pos, end_pos);
                return render_xml_node_to_rgba96(res, doc, pos, child_end, canvas_96,
                                                 nx, ny, nw, nh, is_fg, depth + 1,
                                                 out_fallback_color);
            }
            pos += cs;
        }
        return false;
    }
    if (axml_str_eq(doc, tag_idx, "layer-list")) {
        bool any = false;
        int idx = 0;
        size_t pos = start_pos + csz;
        while (pos + 8 <= end_pos && idx < 8) {
            uint16_t ct = axml_rd_u16(doc->buf + pos);
            uint16_t cc_hdr = axml_rd_u16(doc->buf + pos + 2);
            uint32_t cs = axml_rd_u32(doc->buf + pos + 4);
            if (cs < 8 || cc_hdr < 8 || cc_hdr > cs || (size_t)cs > end_pos - pos) {
                break;
            }
            if (ct == AXML_CHUNK_START_ELEMENT && cs >= 24) {
                size_t item_end = axml_find_matching_end(doc, pos, end_pos);
                int32_t iname = axml_rd_i32(doc->buf + pos + 20);
                if (axml_str_eq(doc, iname, "item")) {
                    struct AxmlAttr iattrs[16];
                    size_t ian = axml_read_elem_attrs(doc, pos, cc_hdr, cs, iattrs, 16);
                    float il = 0.0f, it = 0.0f, ir = 0.0f, ib = 0.0f;
                    parse_insets_from_attrs(doc, iattrs, ian, &il, &it, &ir, &ib);
                    float nx, ny, nw, nh;
                    apply_inset_box(dst_x, dst_y, dst_w, dst_h, il, it, ir, ib,
                                    &nx, &ny, &nw, &nh);
                    bool item_blend = (any || is_fg);
                    bool drew = false;
                    for (size_t i = 0; i < ian; i++) {
                        if (axml_str_eq(doc, iattrs[i].name_idx, "drawable")) {
                            if (iattrs[i].type == AXML_TYPE_REFERENCE && iattrs[i].data != 0) {
                                drew = render_drawable_res_to_rgba96(
                                    res, iattrs[i].data, canvas_96, nx, ny, nw, nh,
                                    item_blend, depth + 1, out_fallback_color);
                            } else {
                                uint32_t col = 0;
                                if (axml_resolve_color(res, doc, &iattrs[i], &col) &&
                                    (col >> 24) > 0) {
                                    fill_rect_rgba96(canvas_96, nx, ny, nw, nh, col, item_blend);
                                    drew = true;
                                }
                            }
                            break;
                        }
                    }
                    if (!drew) {
                        size_t ip = pos + cs;
                        while (ip + 8 <= item_end) {
                            uint16_t sct = axml_rd_u16(doc->buf + ip);
                            uint32_t scs = axml_rd_u32(doc->buf + ip + 4);
                            if (scs < 8 || (size_t)scs > item_end - ip) {
                                break;
                            }
                            if (sct == AXML_CHUNK_START_ELEMENT) {
                                size_t ce = axml_find_matching_end(doc, ip, item_end);
                                drew = render_xml_node_to_rgba96(
                                    res, doc, ip, ce, canvas_96, nx, ny, nw, nh,
                                    item_blend, depth + 1, out_fallback_color);
                                break;
                            }
                            ip += scs;
                        }
                    }
                    if (drew) {
                        any = true;
                    }
                    idx++;
                }
                pos = item_end;
                continue;
            }
            pos += cs;
        }
        return any;
    }
    if (axml_str_eq(doc, tag_idx, "selector")) {
        size_t pos = start_pos + csz;
        while (pos + 8 <= end_pos) {
            uint16_t ct = axml_rd_u16(doc->buf + pos);
            uint16_t cc_hdr = axml_rd_u16(doc->buf + pos + 2);
            uint32_t cs = axml_rd_u32(doc->buf + pos + 4);
            if (cs < 8 || cc_hdr < 8 || cc_hdr > cs || (size_t)cs > end_pos - pos) {
                break;
            }
            if (ct == AXML_CHUNK_START_ELEMENT && cs >= 24) {
                size_t item_end = axml_find_matching_end(doc, pos, end_pos);
                int32_t iname = axml_rd_i32(doc->buf + pos + 20);
                if (axml_str_eq(doc, iname, "item")) {
                    struct AxmlAttr iattrs[12];
                    size_t ian = axml_read_elem_attrs(doc, pos, cc_hdr, cs, iattrs, 12);
                    for (size_t i = 0; i < ian; i++) {
                        if (axml_str_eq(doc, iattrs[i].name_idx, "drawable") &&
                            iattrs[i].type == AXML_TYPE_REFERENCE && iattrs[i].data != 0) {
                            return render_drawable_res_to_rgba96(
                                res, iattrs[i].data, canvas_96, dst_x, dst_y, dst_w, dst_h,
                                is_fg, depth + 1, out_fallback_color);
                        }
                        if (axml_str_eq(doc, iattrs[i].name_idx, "color")) {
                            uint32_t col = 0;
                            if (axml_resolve_color(res, doc, &iattrs[i], &col) && (col >> 24) > 0) {
                                if (!is_fg && out_fallback_color != NULL &&
                                    *out_fallback_color == 0) {
                                    *out_fallback_color = col | 0xFF000000u;
                                }
                                fill_rect_rgba96(canvas_96, dst_x, dst_y, dst_w, dst_h, col, is_fg);
                                return true;
                            }
                        }
                    }
                }
                pos = item_end;
                continue;
            }
            pos += cs;
        }
        return false;
    }
    if (axml_str_eq(doc, tag_idx, "adaptive-icon")) {
        /* Map 108dp adaptive-icon canvas onto dst box so central 72dp fills dst */
        float lx = dst_x - dst_w * 0.25f;
        float ly = dst_y - dst_h * 0.25f;
        float lw = dst_w * 1.5f;
        float lh = dst_h * 1.5f;

        size_t bg_start = 0, bg_end = 0, fg_start = 0, fg_end = 0;
        size_t pos = start_pos + csz;
        while (pos + 8 <= end_pos) {
            uint16_t ct = axml_rd_u16(doc->buf + pos);
            uint32_t cs = axml_rd_u32(doc->buf + pos + 4);
            if (cs < 8 || (size_t)cs > end_pos - pos) {
                break;
            }
            if (ct == AXML_CHUNK_START_ELEMENT && cs >= 24) {
                size_t child_end = axml_find_matching_end(doc, pos, end_pos);
                int32_t cname = axml_rd_i32(doc->buf + pos + 20);
                if (axml_str_eq(doc, cname, "background") && bg_start == 0) {
                    bg_start = pos;
                    bg_end = child_end;
                } else if (axml_str_eq(doc, cname, "foreground") && fg_start == 0) {
                    fg_start = pos;
                    fg_end = child_end;
                }
                pos = child_end;
                continue;
            }
            pos += cs;
        }

        bool bg_rendered = false;
        bool fg_rendered = false;
        for (int pass = 0; pass < 2; pass++) {
            size_t ls = (pass == 0) ? bg_start : fg_start;
            size_t le = (pass == 0) ? bg_end : fg_end;
            bool layer_fg = (pass == 1);
            if (ls == 0 || ls + 24 > le) {
                continue;
            }
            uint16_t lhdr = axml_rd_u16(doc->buf + ls + 2);
            uint32_t lsz = axml_rd_u32(doc->buf + ls + 4);
            struct AxmlAttr lattrs[16];
            size_t lan = axml_read_elem_attrs(doc, ls, lhdr, lsz, lattrs, 16);
            float il = 0.0f, it = 0.0f, ir = 0.0f, ib = 0.0f;
            parse_insets_from_attrs(doc, lattrs, lan, &il, &it, &ir, &ib);
            float nx, ny, nw, nh;
            apply_inset_box(lx, ly, lw, lh, il, it, ir, ib, &nx, &ny, &nw, &nh);

            bool drew = false;
            for (size_t i = 0; i < lan; i++) {
                if (axml_str_eq(doc, lattrs[i].name_idx, "drawable")) {
                    if (lattrs[i].type == AXML_TYPE_REFERENCE && lattrs[i].data != 0) {
                        drew = render_drawable_res_to_rgba96(res, lattrs[i].data, canvas_96,
                                                             nx, ny, nw, nh,
                                                             layer_fg, depth + 1,
                                                             out_fallback_color);
                    } else {
                        uint32_t col = 0;
                        if (axml_resolve_color(res, doc, &lattrs[i], &col) && (col >> 24) > 0) {
                            if (!layer_fg && out_fallback_color != NULL) {
                                *out_fallback_color = col | 0xFF000000u;
                            }
                            fill_rect_rgba96(canvas_96, nx, ny, nw, nh, col, layer_fg);
                            drew = true;
                        }
                    }
                    break;
                }
            }
            if (!drew) {
                size_t ip = ls + lsz;
                while (ip + 8 <= le) {
                    uint16_t sct = axml_rd_u16(doc->buf + ip);
                    uint32_t scs = axml_rd_u32(doc->buf + ip + 4);
                    if (scs < 8 || (size_t)scs > le - ip) {
                        break;
                    }
                    if (sct == AXML_CHUNK_START_ELEMENT) {
                        size_t ce = axml_find_matching_end(doc, ip, le);
                        drew = render_xml_node_to_rgba96(res, doc, ip, ce, canvas_96,
                                                         nx, ny, nw, nh, layer_fg, depth + 1,
                                                         out_fallback_color);
                        break;
                    }
                    ip += scs;
                }
            }
            if (pass == 0) {
                bg_rendered = drew;
            } else {
                fg_rendered = drew;
            }
        }
        /* If <foreground> was specified but failed (e.g. lives in a split APK), return false so caller retries with split Resources! */
        return fg_rendered || (fg_start == 0 && bg_rendered);
    }

    return false;
}

static bool render_drawable_res_to_rgba96(void *res,
                                          uint32_t res_id,
                                          uint8_t *canvas_96,
                                          float dst_x,
                                          float dst_y,
                                          float dst_w,
                                          float dst_h,
                                          bool is_fg,
                                          int depth,
                                          uint32_t *out_fallback_color) {
    if (res == NULL || res_id == 0 || depth > 4 || !g_icon_apis.tier3_ready) {
        return false;
    }

    void *d = NULL;
    struct RResPtr dr = g_icon_apis.res_load_drawable(res, res_id);
    if (dr.tag == 0) {
        d = dr.u.ptr;
    } else {
        drop_rvec_like(&dr.u.err, dr.u.err.vtable);
    }

    if ((d == NULL || g_icon_apis.drawable_is_empty(d)) &&
        g_icon_apis.res_get_drawable_for_density != NULL) {
        if (d != NULL) {
            g_icon_apis.drawable_drop(d);
            d = NULL;
        }
        struct RResPtr dr2 = g_icon_apis.res_get_drawable_for_density(res, res_id, 480u);
        if (dr2.tag == 0) {
            d = dr2.u.ptr;
        } else {
            drop_rvec_like(&dr2.u.err, dr2.u.err.vtable);
        }
    }

    if (d == NULL || g_icon_apis.drawable_is_empty(d)) {
        if (d != NULL) {
            g_icon_apis.drawable_drop(d);
        }
        uint32_t argb = 0;
        if (resolve_color_res_id(res, res_id, &argb) && (argb >> 24) > 0) {
            if (!is_fg && out_fallback_color != NULL) {
                *out_fallback_color = argb | 0xFF000000u;
            }
            fill_rect_rgba96(canvas_96, dst_x, dst_y, dst_w, dst_h, argb, is_fg);
            return true;
        }
        return false;
    }

    if (g_icon_apis.drawable_is_color(d)) {
        bool ok = false;
        uint64_t cv = g_icon_apis.drawable_color_value(d);
        if ((cv & 1u) == 0) {
            uint32_t argb = (uint32_t)(cv >> 32);
            if ((argb >> 24) > 0) {
                if (!is_fg && out_fallback_color != NULL) {
                    *out_fallback_color = argb | 0xFF000000u;
                }
                fill_rect_rgba96(canvas_96, dst_x, dst_y, dst_w, dst_h, argb, is_fg);
                ok = true;
            }
        }
        g_icon_apis.drawable_drop(d);
        return ok;
    }

    const struct ByteSlice *bs = g_icon_apis.drawable_get_data(d);
    if (bs == NULL || bs->ptr == NULL || bs->len == 0) {
        g_icon_apis.drawable_drop(d);
        return false;
    }

    if (is_raster_bytes(bs->ptr, bs->len)) {
        uint8_t *rgba = NULL;
        int sw = 0, sh = 0;
        bool ok = false;
        if (decode_bytes_to_rgba(bs->ptr, bs->len, &rgba, &sw, &sh)) {
            blit_rgba_into_rect(canvas_96, rgba, sw, sh, dst_x, dst_y, dst_w, dst_h, is_fg);
            free(rgba);
            ok = true;
        }
        g_icon_apis.drawable_drop(d);
        return ok;
    }

    if (is_binary_xml_bytes(bs->ptr, bs->len) && bs->len <= ICON_MAX_XML_BYTES) {
        size_t xlen = bs->len;
        uint8_t *xbuf = (uint8_t *)malloc(xlen);
        if (xbuf == NULL) {
            g_icon_apis.drawable_drop(d);
            return false;
        }
        memcpy(xbuf, bs->ptr, xlen);
        /* Drop Rust Drawable immediately before recursing into child resources */
        g_icon_apis.drawable_drop(d);

        bool ok = false;
        struct AxmlDoc doc;
        if (axml_init(&doc, xbuf, xlen)) {
            size_t pos = axml_rd_u16(doc.buf + 2);
            while (pos + 8 <= doc.len) {
                uint16_t ct = axml_rd_u16(doc.buf + pos);
                uint32_t cs = axml_rd_u32(doc.buf + pos + 4);
                if (cs < 8 || (size_t)cs > doc.len - pos) {
                    break;
                }
                if (ct == AXML_CHUNK_START_ELEMENT) {
                    size_t root_end = axml_find_matching_end(&doc, pos, doc.len);
                    ok = render_xml_node_to_rgba96(res, &doc, pos, root_end, canvas_96,
                                                   dst_x, dst_y, dst_w, dst_h, is_fg, depth,
                                                   out_fallback_color);
                    break;
                }
                pos += cs;
            }
        }
        free(xbuf);
        return ok;
    }

    g_icon_apis.drawable_drop(d);
    return false;
}

static void *create_split_resources(void *base_res, const void *app_info) {
    if (!g_icon_apis.split_res_ready || base_res == NULL || app_info == NULL) {
        return NULL;
    }
    struct ROptRVecRStr splits = g_icon_apis.app_get_split_source_dirs(app_info);
    if (splits.tag != 0 || splits.vec.len == 0 || splits.vec.data == NULL) {
        if (splits.tag == 0) {
            drop_rvec_like(&splits.vec, splits.vec.vtable);
        }
        return NULL;
    }

    void *am = g_icon_apis.am_new();
    if (am == NULL) {
        drop_rvec_like(&splits.vec, splits.vec.vtable);
        return NULL;
    }

    size_t added = 0;
    struct ROptRStr src_dir = g_icon_apis.app_get_source_dir(app_info);
    if (src_dir.tag == 0) {
        if (src_dir.str.data != NULL && src_dir.str.len > 0) {
            if (g_icon_apis.am_add_path(am, (const char *)src_dir.str.data, src_dir.str.len) != 0) {
                added++;
            }
        }
        drop_rvec_like(&src_dir.str, src_dir.str.vtable);
    }

    for (size_t i = 0; i < splits.vec.len; i++) {
        const struct RString *sp = &splits.vec.data[i];
        if (sp->data != NULL && sp->len > 0) {
            if (g_icon_apis.am_add_path(am, (const char *)sp->data, sp->len) != 0) {
                added++;
            }
        }
    }
    drop_rvec_like(&splits.vec, splits.vec.vtable);

    if (added == 0) {
        g_icon_apis.am_delete(am);
        return NULL;
    }

    /* Fetch metrics first so failure doesn't leak cfg */
    struct RResPtr mr = g_icon_apis.res_get_metrics(base_res);
    if (mr.tag != 0 || mr.u.ptr == NULL) {
        if (mr.tag != 0) {
            drop_rvec_like(&mr.u.err, mr.u.err.vtable);
        }
        g_icon_apis.am_delete(am);
        return NULL;
    }

    void *cfg = g_icon_apis.res_get_config(base_res);
    if (cfg == NULL) {
        g_icon_apis.am_delete(am);
        return NULL;
    }

    /* Resources_with_configuration consumes am, cfg, and mr.u.ptr */
    struct RResPtr rr = g_icon_apis.res_with_config(am, cfg, mr.u.ptr);
    if (rr.tag != 0) {
        drop_rvec_like(&rr.u.err, rr.u.err.vtable);
        return NULL;
    }
    return rr.u.ptr;
}

static bool try_render_icon_candidates(void *res,
                                       const uint32_t *cands,
                                       size_t cand_count,
                                       uint8_t *canvas_96,
                                       uint32_t *out_fallback_color) {
    if (res == NULL || cands == NULL || cand_count == 0) {
        return false;
    }
    for (size_t i = 0; i < cand_count; i++) {
        memset(canvas_96, 0, (size_t)ICON_OUT_SIZE * ICON_OUT_SIZE * 4u);
        if (render_drawable_res_to_rgba96(res,
                                          cands[i],
                                          canvas_96,
                                          0.0f,
                                          0.0f,
                                          (float)ICON_OUT_SIZE,
                                          (float)ICON_OUT_SIZE,
                                          false,
                                          0,
                                          out_fallback_color)) {
            if (buffer_has_nonzero_alpha(canvas_96)) {
                return true;
            }
        }
    }
    return false;
}

static bool load_icon_rgba96(const char *pkg,
                             const char *cls,
                             uint32_t act_icon_res,
                             const uint8_t *mem_rgba,
                             int mem_w,
                             int mem_h,
                             uint8_t *out_rgba96,
                             uint32_t *out_fallback_color,
                             const char **out_tier) {
    *out_fallback_color = 0;
    *out_tier = "none";
    if (!g_icon_apis.decode_ready || pkg == NULL || pkg[0] == '\0' || out_rgba96 == NULL) {
        return false;
    }

    memset(out_rgba96, 0, (size_t)ICON_OUT_SIZE * ICON_OUT_SIZE * 4u);

    /* Tier 0: Active MIUI theme icon pack (/data/system/theme/icons) */
    if (try_load_active_theme_icon(pkg, cls, out_rgba96)) {
        apply_miui_squircle_mask(out_rgba96);
        *out_tier = "theme_zip";
        return true;
    }

    /* Tier 1: /product/media/theme/miui_mod_icons/<pkg>.png or <cls>.png */
    if (try_load_mod_icon_png(pkg, out_rgba96) ||
        (cls != NULL && cls[0] != '\0' && try_load_mod_icon_png(cls, out_rgba96))) {
        apply_miui_squircle_mask(out_rgba96);
        *out_tier = "mod_png";
        return true;
    }

    /* Tier 2: TaskDescription in-memory icon */
    if (mem_rgba != NULL && mem_w > 0 && mem_h > 0) {
        memset(out_rgba96, 0, (size_t)ICON_OUT_SIZE * ICON_OUT_SIZE * 4u);
        blit_rgba_into_rect(out_rgba96, mem_rgba, mem_w, mem_h,
                            0.0f, 0.0f, (float)ICON_OUT_SIZE, (float)ICON_OUT_SIZE, false);
        apply_miui_squircle_mask(out_rgba96);
        *out_tier = "task_mem";
        return true;
    }

    /* Tier 3: Package Resources + Drawable (raster, adaptive-icon, inset, vector, shape, split APKs) */
    fn_get_resources_t get_res_fn = (fn_get_resources_t)atomic_load(&g_get_resources_atomic);
    if (g_icon_apis.tier3_ready && get_res_fn != NULL) {
        void *app_info = NULL;
        uint32_t app_icon_res = 0;
        uint32_t round_icon_res = 0;
        if (g_icon_apis.pm_get_app_info != NULL && g_icon_apis.app_drop != NULL) {
            struct RResPmAppInfo pr = g_icon_apis.pm_get_app_info(pkg, strlen(pkg), 0);
            if (pr.tag == 0) {
                app_info = pr.u.ptr;
                if (app_info != NULL) {
                    if (g_icon_apis.app_get_icon_res != NULL) {
                        app_icon_res = g_icon_apis.app_get_icon_res(app_info);
                    }
                    if (g_icon_apis.app_get_round_icon_res != NULL) {
                        round_icon_res = g_icon_apis.app_get_round_icon_res(app_info);
                    }
                }
            } else {
                drop_rvec_like(&pr.u.err.msg, pr.u.err.msg.vtable);
            }
        }

        uint32_t cands[3];
        size_t cand_count = 0;
        uint32_t raw_ids[3] = {act_icon_res, app_icon_res, round_icon_res};
        for (int i = 0; i < 3; i++) {
            uint32_t id = raw_ids[i];
            if (id == 0) continue;
            bool dup = false;
            for (size_t j = 0; j < cand_count; j++) {
                if (cands[j] == id) { dup = true; break; }
            }
            if (!dup) cands[cand_count++] = id;
        }

        if (cand_count > 0) {
            struct GetResourcesRet rr = get_res_fn(pkg, strlen(pkg));
            if (rr.is_err == 0 && rr.val != NULL) {
                void *res = rr.val;
                bool rendered = try_render_icon_candidates(res, cands, cand_count,
                                                           out_rgba96, out_fallback_color);
                if (rendered) {
                    *out_tier = "res_drawable";
                } else if (app_info != NULL) {
                    void *split_res = create_split_resources(res, app_info);
                    if (split_res != NULL) {
                        if (try_render_icon_candidates(split_res, cands, cand_count,
                                                       out_rgba96, out_fallback_color)) {
                            rendered = true;
                            *out_tier = "res_split";
                        }
                        g_icon_apis.res_drop(split_res);
                    }
                }
                g_icon_apis.res_drop(res);
                if (rendered) {
                    apply_miui_squircle_mask(out_rgba96);
                    if (app_info != NULL && g_icon_apis.app_drop != NULL) {
                        g_icon_apis.app_drop(app_info);
                    }
                    return true;
                }
            } else if (rr.is_err != 0 && rr.val != NULL) {
                drop_anyhow_error_box(rr.val);
            }
        }

        if (app_info != NULL && g_icon_apis.app_drop != NULL) {
            g_icon_apis.app_drop(app_info);
        }
    }

    return false;
}

static bool icon_cache_lookup(const char *pkg, uint8_t *out_rgba96, bool *out_has_icon) {
    if (pkg == NULL || pkg[0] == '\0') return false;
    pthread_mutex_lock(&g_icon_lock);
    for (int i = 0; i < ICON_CACHE_CAP; i++) {
        if (g_icon_cache[i].valid && strcmp(g_icon_cache[i].pkg, pkg) == 0) {
            g_icon_cache[i].lru_tick = ++g_icon_lru_clock;
            if (out_rgba96 != NULL && g_icon_cache[i].has_icon) {
                memcpy(out_rgba96, g_icon_cache[i].rgba, sizeof(g_icon_cache[i].rgba));
            }
            if (out_has_icon != NULL) {
                *out_has_icon = g_icon_cache[i].has_icon;
            }
            pthread_mutex_unlock(&g_icon_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_icon_lock);
    return false;
}

static void icon_cache_insert(const char *pkg, const uint8_t *rgba96, bool has_icon, uint32_t fb_color) {
    if (pkg == NULL || pkg[0] == '\0') return;
    pthread_mutex_lock(&g_icon_lock);
    int target = -1;
    for (int i = 0; i < ICON_CACHE_CAP; i++) {
        if (g_icon_cache[i].valid && strcmp(g_icon_cache[i].pkg, pkg) == 0) {
            target = i;
            break;
        }
    }
    if (target < 0) {
        for (int i = 0; i < ICON_CACHE_CAP; i++) {
            if (!g_icon_cache[i].valid) {
                target = i;
                break;
            }
        }
    }
    if (target < 0) {
        uint64_t oldest = UINT64_MAX;
        target = 0;
        for (int i = 0; i < ICON_CACHE_CAP; i++) {
            if (g_icon_cache[i].lru_tick < oldest) {
                oldest = g_icon_cache[i].lru_tick;
                target = i;
            }
        }
    }
    strncpy(g_icon_cache[target].pkg, pkg, sizeof(g_icon_cache[target].pkg) - 1);
    g_icon_cache[target].pkg[sizeof(g_icon_cache[target].pkg) - 1] = '\0';
    if (has_icon && rgba96 != NULL) {
        memcpy(g_icon_cache[target].rgba, rgba96, sizeof(g_icon_cache[target].rgba));
    }
    g_icon_cache[target].has_icon = has_icon;
    g_icon_cache[target].fallback_color = fb_color;
    g_icon_cache[target].lru_tick = ++g_icon_lru_clock;
    g_icon_cache[target].valid = true;
    pthread_mutex_unlock(&g_icon_lock);
}

struct PrevTaskMeta {
    int32_t task_id;
    char pkg[128];
    char cls[128];
    uint32_t act_icon_res;
    uint8_t *mem_rgba;
    int mem_w;
    int mem_h;
};

static void copy_str_slice_cstr(char *dst, size_t dst_cap, struct StrSlice s) {
    if (dst == NULL || dst_cap == 0) return;
    dst[0] = '\0';
    if (s.ptr == NULL || s.len == 0) return;
    size_t n = s.len < dst_cap - 1 ? s.len : dst_cap - 1;
    memcpy(dst, s.ptr, n);
    dst[n] = '\0';
}

static int32_t find_previous_task_info(int32_t cur_tid,
                                       int32_t cur_display,
                                       int32_t flags,
                                       struct PrevTaskMeta *out_meta) {
    struct RResRVecPtr rec_res = g_task_apis.get_recent_tasks(20, flags);
    if (rec_res.tag != 0) {
        LOGW("Task_get_recent_tasks(flags=%d) failed: %.*s",
             flags,
             (int)rec_res.u.err.len,
             rec_res.u.err.data ? (const char *)rec_res.u.err.data : "");
        drop_rvec_like(&rec_res.u.err, rec_res.u.err.vtable);
        return -1;
    }

    int32_t primary_tid = -1;
    int32_t fallback_tid = -1;
    void *primary_info = NULL;
    void *fallback_info = NULL;
    size_t len = rec_res.u.vec.len;
    void **items = rec_res.u.vec.data;

    for (size_t i = 0; i < len && items != NULL; i++) {
        void *info = items[i];
        if (info == NULL) {
            continue;
        }
        int32_t tid = g_task_apis.recent_get_task_id(info);
        int32_t atype = g_task_apis.recent_get_top_activity_type(info);
        int32_t did = g_task_apis.recent_get_display_id(info);
        const void *cfg = g_task_apis.recent_get_configuration(info);
        const void *wcfg = cfg ? g_task_apis.cfg_get_window_config(cfg) : NULL;
        int32_t wmode = wcfg ? g_task_apis.wcfg_get_windowing_mode(wcfg) : 0;

        if (tid > 0 && tid != cur_tid && atype == ACTIVITY_TYPE_STANDARD && did == cur_display) {
            if (fallback_tid < 0) {
                fallback_tid = tid;
                fallback_info = info;
            }
            if (primary_tid < 0 && wmode != WINDOWING_MODE_PINNED && wmode != WINDOWING_MODE_FREEFORM) {
                primary_tid = tid;
                primary_info = info;
            }
        }
    }

    int32_t chosen_tid = primary_tid > 0 ? primary_tid : fallback_tid;
    void *chosen_info = primary_tid > 0 ? primary_info : fallback_info;

    if (out_meta != NULL && chosen_tid > 0 && chosen_info != NULL) {
        memset(out_meta, 0, sizeof(*out_meta));
        out_meta->task_id = chosen_tid;

        const void *cn = NULL;
        if (g_icon_apis.recent_get_base_activity != NULL) {
            cn = g_icon_apis.recent_get_base_activity(chosen_info);
        }
        if (cn == NULL && g_icon_apis.recent_get_top_activity != NULL) {
            cn = g_icon_apis.recent_get_top_activity(chosen_info);
        }
        if (cn == NULL && g_icon_apis.recent_get_base_intent != NULL &&
            g_icon_apis.intent_get_component != NULL) {
            const void *intent = g_icon_apis.recent_get_base_intent(chosen_info);
            if (intent != NULL) {
                cn = g_icon_apis.intent_get_component(intent);
            }
        }
        if (cn != NULL && g_icon_apis.cn_get_pkg != NULL) {
            copy_str_slice_cstr(out_meta->pkg, sizeof(out_meta->pkg), g_icon_apis.cn_get_pkg(cn));
            if (g_icon_apis.cn_get_cls != NULL) {
                copy_str_slice_cstr(out_meta->cls, sizeof(out_meta->cls),
                                    g_icon_apis.cn_get_cls(cn));
            }
        }
        if (g_icon_apis.recent_get_top_activity_info != NULL &&
            g_icon_apis.act_get_icon_res != NULL) {
            const void *ai = g_icon_apis.recent_get_top_activity_info(chosen_info);
            if (ai != NULL) {
                out_meta->act_icon_res = g_icon_apis.act_get_icon_res(ai);
            }
        }
        /* Extract in_memory_icon pixels only if pkg is not already in cache, and BEFORE drop_rvec_like */
        bool cached = false;
        if (out_meta->pkg[0] != '\0') {
            pthread_mutex_lock(&g_icon_lock);
            for (int i = 0; i < ICON_CACHE_CAP; i++) {
                if (g_icon_cache[i].valid && strcmp(g_icon_cache[i].pkg, out_meta->pkg) == 0) {
                    cached = true;
                    break;
                }
            }
            pthread_mutex_unlock(&g_icon_lock);
        }
        if (!cached && g_icon_apis.recent_get_task_desc != NULL &&
            g_icon_apis.td_get_in_memory_icon != NULL) {
            const void *td = g_icon_apis.recent_get_task_desc(chosen_info);
            if (td != NULL) {
                const void *mem_bmp = g_icon_apis.td_get_in_memory_icon(td);
                if (mem_bmp != NULL) {
                    extract_rgba_from_rust_bitmap(mem_bmp,
                                                  &out_meta->mem_rgba,
                                                  &out_meta->mem_w,
                                                  &out_meta->mem_h);
                }
            }
        }
    }

    drop_rvec_like(&rec_res.u.vec, rec_res.u.vec.vtable);
    return chosen_tid;
}

static int32_t get_current_task_info(int32_t *out_display) {
    int32_t cur_tid = -1;
    int32_t cur_display = 0;

    struct RResRVecPtr run_res = g_task_apis.get_running_tasks != NULL
                                     ? g_task_apis.get_running_tasks(5)
                                     : g_task_apis.get_tasks(5, 0, 0, -1);
    if (run_res.tag == 0) {
        size_t len = run_res.u.vec.len;
        void **items = run_res.u.vec.data;
        for (size_t i = 0; i < len && items != NULL; i++) {
            if (items[i] == NULL) continue;
            int32_t tid = g_task_apis.running_get_task_id(items[i]);
            int32_t atype = g_task_apis.running_get_top_activity_type(items[i]);
            int32_t did = g_task_apis.running_get_display_id(items[i]);
            if (i == 0) cur_display = did;
            if (atype == ACTIVITY_TYPE_STANDARD && tid > 0) {
                cur_tid = tid;
                cur_display = did;
                break;
            }
            if (atype == 2 /* ACTIVITY_TYPE_HOME */) {
                cur_tid = -1;
                cur_display = did;
                break;
            }
        }
        drop_rvec_like(&run_res.u.vec, run_res.u.vec.vtable);
    } else {
        LOGW("Task_get_running_tasks failed: %.*s",
             (int)run_res.u.err.len,
             run_res.u.err.data ? (const char *)run_res.u.err.data : "");
        drop_rvec_like(&run_res.u.err, run_res.u.err.vtable);
    }
    if (out_display != NULL) {
        *out_display = cur_display;
    }
    return cur_tid;
}

void hc_back_local_set_get_resources(void *fn) {
    atomic_store(&g_get_resources_atomic, fn);
    g_get_resources_fn = (fn_get_resources_t)fn;
    LOGI("get_resources bound=%p", fn);
}

/* ---------------- ELF / .gnu_debugdata scanner for get_resources ---------------- */

struct ISzAlloc {
    void *(*Alloc)(const struct ISzAlloc *p, size_t size);
    void (*Free)(const struct ISzAlloc *p, void *address);
};

typedef void (*fn_CrcGenerateTable_t)(void);
typedef void (*fn_Crc64GenerateTable_t)(void);
typedef void (*fn_XzUnpacker_Construct_t)(void *p, const struct ISzAlloc *alloc);
typedef void (*fn_XzUnpacker_Init_t)(void *p);
typedef int (*fn_XzUnpacker_Code_t)(void *p,
                                    uint8_t *dest,
                                    size_t *destLen,
                                    const uint8_t *src,
                                    size_t *srcLen,
                                    int srcWasFinished,
                                    int finishMode,
                                    int *status);
typedef void (*fn_XzUnpacker_Free_t)(void *p);
typedef int (*fn_XzUnpacker_IsStreamWasFinished_t)(const void *p);

static void *sz_alloc_fn(const struct ISzAlloc *p, size_t size) {
    (void)p;
    return size == 0 ? NULL : malloc(size);
}

static void sz_free_fn(const struct ISzAlloc *p, void *address) {
    (void)p;
    free(address);
}

static pthread_once_t g_lzma_crc_once = PTHREAD_ONCE_INIT;
static fn_CrcGenerateTable_t g_crc_gen = NULL;
static fn_Crc64GenerateTable_t g_crc64_gen = NULL;

static void init_lzma_crc_tables(void) {
    if (g_crc_gen != NULL) g_crc_gen();
    if (g_crc64_gen != NULL) g_crc64_gen();
}

static uint8_t *decompress_xz_with_system_liblzma(const uint8_t *in_buf,
                                                  size_t in_len,
                                                  size_t *out_len) {
    const char *lzma_path = "/system/lib64/liblzma.so";
    fn_CrcGenerateTable_t crc_gen =
        (fn_CrcGenerateTable_t)resolve_public_sym(lzma_path, "CrcGenerateTable");
    fn_Crc64GenerateTable_t crc64_gen =
        (fn_Crc64GenerateTable_t)resolve_public_sym(lzma_path, "Crc64GenerateTable");
    fn_XzUnpacker_Construct_t xz_construct =
        (fn_XzUnpacker_Construct_t)resolve_public_sym(lzma_path, "XzUnpacker_Construct");
    fn_XzUnpacker_Init_t xz_init =
        (fn_XzUnpacker_Init_t)resolve_public_sym(lzma_path, "XzUnpacker_Init");
    fn_XzUnpacker_Code_t xz_code =
        (fn_XzUnpacker_Code_t)resolve_public_sym(lzma_path, "XzUnpacker_Code");
    fn_XzUnpacker_Free_t xz_free =
        (fn_XzUnpacker_Free_t)resolve_public_sym(lzma_path, "XzUnpacker_Free");
    fn_XzUnpacker_IsStreamWasFinished_t xz_finished =
        (fn_XzUnpacker_IsStreamWasFinished_t)resolve_public_sym(
            lzma_path, "XzUnpacker_IsStreamWasFinished");

    if (!xz_construct || !xz_init || !xz_code || !xz_free || !xz_finished) {
        return NULL;
    }

    g_crc_gen = crc_gen;
    g_crc64_gen = crc64_gen;
    pthread_once(&g_lzma_crc_once, init_lzma_crc_tables);

    uint8_t *unpacker = (uint8_t *)calloc(1, 4096);
    if (unpacker == NULL) return NULL;
    struct ISzAlloc alloc = {sz_alloc_fn, sz_free_fn};
    xz_construct(unpacker, &alloc);
    xz_init(unpacker);

    size_t out_cap = 2u * 1024u * 1024u;
    const size_t max_cap = 32u * 1024u * 1024u;
    uint8_t *out_buf = (uint8_t *)malloc(out_cap);
    if (out_buf == NULL) {
        xz_free(unpacker);
        free(unpacker);
        return NULL;
    }

    size_t in_pos = 0;
    size_t out_pos = 0;
    bool ok = false;

    for (;;) {
        if (out_cap - out_pos < 256u * 1024u) {
            if (out_cap >= max_cap) break;
            size_t new_cap = out_cap * 2;
            if (new_cap > max_cap) new_cap = max_cap;
            uint8_t *grown = (uint8_t *)realloc(out_buf, new_cap);
            if (grown == NULL) break;
            out_buf = grown;
            out_cap = new_cap;
        }
        size_t in_chunk = in_len - in_pos;
        size_t out_chunk = out_cap - out_pos;
        int status = 0;
        int rc = xz_code(unpacker, out_buf + out_pos, &out_chunk,
                         in_buf + in_pos, &in_chunk, 1, 0, &status);
        in_pos += in_chunk;
        out_pos += out_chunk;
        if (rc != 0) break;
        if (status == 1 || xz_finished(unpacker)) {
            ok = true;
            break;
        }
        if (in_chunk == 0 && out_chunk == 0) {
            if (in_pos == in_len) ok = out_pos > 0;
            break;
        }
    }

    xz_free(unpacker);
    free(unpacker);
    if (!ok) {
        free(out_buf);
        return NULL;
    }
    *out_len = out_pos;
    return out_buf;
}

static uintptr_t scan_elf_symtab_for_get_resources(const uint8_t *buf, size_t len) {
    if (buf == NULL || len < sizeof(Elf64_Ehdr)) return 0;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_shentsize != sizeof(Elf64_Shdr) ||
        eh->e_shnum == 0 ||
        eh->e_shoff > len ||
        (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > len - eh->e_shoff) {
        return 0;
    }
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type != SHT_SYMTAB && sh[i].sh_type != SHT_DYNSYM) continue;
        if (sh[i].sh_link >= eh->e_shnum) continue;
        const Elf64_Shdr *str = &sh[sh[i].sh_link];
        if (sh[i].sh_offset > len || sh[i].sh_size > len - sh[i].sh_offset) continue;
        if (str->sh_offset > len || str->sh_size > len - str->sh_offset) continue;
        const Elf64_Sym *syms = (const Elf64_Sym *)(buf + sh[i].sh_offset);
        size_t count = sh[i].sh_size / sizeof(Elf64_Sym);
        const char *strtab = (const char *)(buf + str->sh_offset);
        for (size_t k = 0; k < count; k++) {
            if (syms[k].st_value == 0 || syms[k].st_name >= str->sh_size) continue;
            const char *name = strtab + syms[k].st_name;
            if (strstr(name, "hyper_foundation") != NULL &&
                strstr(name, "resources_util") != NULL &&
                strstr(name, "13get_resources") != NULL) {
                return (uintptr_t)syms[k].st_value;
            }
        }
    }
    return 0;
}

void hc_back_local_resolve_get_resources(const void *elf_bytes, size_t elf_len, uintptr_t load_base) {
    if (atomic_load(&g_get_resources_atomic) != NULL) return;
    if (elf_bytes == NULL || elf_len < sizeof(Elf64_Ehdr) || load_base == 0) return;

    const uint8_t *buf = (const uint8_t *)elf_bytes;
    uintptr_t va = scan_elf_symtab_for_get_resources(buf, elf_len);
    if (va != 0) {
        hc_back_local_set_get_resources((void *)(load_base + va));
        return;
    }

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)buf;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_shentsize != sizeof(Elf64_Shdr) ||
        eh->e_shnum == 0 || eh->e_shstrndx >= eh->e_shnum ||
        eh->e_shoff > elf_len ||
        (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr) > elf_len - eh->e_shoff) {
        return;
    }
    const Elf64_Shdr *sh = (const Elf64_Shdr *)(buf + eh->e_shoff);
    const Elf64_Shdr *shstr = &sh[eh->e_shstrndx];
    if (shstr->sh_offset > elf_len || shstr->sh_size > elf_len - shstr->sh_offset) return;
    const char *names = (const char *)(buf + shstr->sh_offset);

    for (uint16_t i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_name >= shstr->sh_size) continue;
        if (strcmp(names + sh[i].sh_name, ".gnu_debugdata") != 0) continue;
        if (sh[i].sh_size == 0 || sh[i].sh_size > 16u * 1024u * 1024u) break;
        if (sh[i].sh_offset > elf_len || sh[i].sh_size > elf_len - sh[i].sh_offset) break;
        size_t dbg_len = 0;
        uint8_t *dbg_elf = decompress_xz_with_system_liblzma(
            buf + sh[i].sh_offset, (size_t)sh[i].sh_size, &dbg_len);
        if (dbg_elf != NULL) {
            va = scan_elf_symtab_for_get_resources(dbg_elf, dbg_len);
            free(dbg_elf);
            if (va != 0) {
                hc_back_local_set_get_resources((void *)(load_base + va));
            }
        }
        break;
    }
}

bool hc_back_local_preload(int32_t *out_task_id, uint8_t *out_rgba96, bool *out_has_icon) {
    if (out_task_id != NULL) *out_task_id = -1;
    if (out_has_icon != NULL) *out_has_icon = false;

    ensure_task_apis();
    ensure_icon_apis();
    if (!g_task_apis.ready) {
        return false;
    }

    int32_t cur_display = 0;
    int32_t cur_tid = get_current_task_info(&cur_display);

    struct PrevTaskMeta meta;
    memset(&meta, 0, sizeof(meta));
    int32_t target_tid =
        find_previous_task_info(cur_tid, cur_display, RECENT_IGNORE_UNAVAILABLE, &meta);
    if (target_tid <= 0) {
        free(meta.mem_rgba);
        memset(&meta, 0, sizeof(meta));
        target_tid = find_previous_task_info(cur_tid, cur_display, 0, &meta);
    }

    if (target_tid <= 0) {
        free(meta.mem_rgba);
        return false;
    }

    if (out_task_id != NULL) *out_task_id = target_tid;

    if (meta.pkg[0] == '\0') {
        free(meta.mem_rgba);
        return true;
    }

    bool cached_has_icon = false;
    if (icon_cache_lookup(meta.pkg, out_rgba96, &cached_has_icon)) {
        free(meta.mem_rgba);
        if (out_has_icon != NULL) *out_has_icon = cached_has_icon;
        LOGI("preloaded cached icon pkg='%s' cur=%d target=%d", meta.pkg, cur_tid, target_tid);
        return true;
    }

    uint8_t local_buf[ICON_OUT_SIZE * ICON_OUT_SIZE * 4];
    uint8_t *dst = out_rgba96 != NULL ? out_rgba96 : local_buf;
    uint32_t fb_color = 0;
    const char *tier = "none";
    bool ok = load_icon_rgba96(meta.pkg, meta.cls, meta.act_icon_res,
                               meta.mem_rgba, meta.mem_w, meta.mem_h,
                               dst, &fb_color, &tier);
    free(meta.mem_rgba);
    if (!ok) {
        uint32_t c = fb_color != 0 ? fb_color : 0xFF607D8Bu;
        uint8_t r = (uint8_t)((c >> 16) & 0xFFu);
        uint8_t g = (uint8_t)((c >> 8) & 0xFFu);
        uint8_t b = (uint8_t)(c & 0xFFu);
        for (size_t i = 0; i < (size_t)ICON_OUT_SIZE * ICON_OUT_SIZE; i++) {
            dst[i * 4 + 0] = r;
            dst[i * 4 + 1] = g;
            dst[i * 4 + 2] = b;
            dst[i * 4 + 3] = 255;
        }
        apply_miui_squircle_mask(dst);
        ok = true;
    }
    icon_cache_insert(meta.pkg, dst, ok, fb_color);
    if (out_has_icon != NULL) *out_has_icon = ok;
    LOGI("preloaded local icon pkg='%s' tid=%d tier=%s ok=%d", meta.pkg, target_tid, tier, ok ? 1 : 0);
    return true;
}

bool hc_back_local_haptic(void *runtime_arc) {
    if (runtime_arc == NULL) {
        return false;
    }
    ensure_task_apis();
    fn_haptic_ext_t fn = g_task_apis.haptic_ext;
    if (fn == NULL) {
        return false;
    }
    void *shared_slot = runtime_arc;
    fn(&shared_slot, 0);
    return true;
}

bool hc_back_local_switch(int32_t expected_task_id) {
    ensure_task_apis();
    if (!g_task_apis.ready) {
        LOGW("cannot switch: Task/Scene APIs unavailable");
        return false;
    }

    int32_t target_tid = expected_task_id;
    if (target_tid <= 0) {
        int32_t cur_display = 0;
        int32_t cur_tid = get_current_task_info(&cur_display);
        target_tid = find_previous_task_info(cur_tid, cur_display, RECENT_IGNORE_UNAVAILABLE, NULL);
        if (target_tid <= 0) {
            target_tid = find_previous_task_info(cur_tid, cur_display, 0, NULL);
        }
    }
    if (target_tid <= 0) {
        LOGI("no previous standard task found");
        return false;
    }

    void *bundle = g_task_apis.bundle_default();
    struct RResI32 start_res = g_task_apis.start_activity_from_recents(target_tid, bundle);
    bool ok = (start_res.tag == 0);
    if (ok) {
        LOGI("switched locally to task %d rc=%d", target_tid, start_res.val);
    } else {
        struct RString err;
        memcpy(&err, start_res.rest, sizeof(err));
        LOGW("start_activity_from_recents(%d) failed: %.*s",
             target_tid,
             (int)err.len,
             err.data ? (const char *)err.data : "");
        drop_rvec_like(&err, err.vtable);
    }
    if (bundle != NULL) {
        g_task_apis.bundle_drop(bundle);
    }
    return ok;
}
