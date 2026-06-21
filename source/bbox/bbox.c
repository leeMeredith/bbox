/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 JD Clemon Lee Meredith
 */

/**
 * bbox.c — Bounding Box UI External for Max
 * A spatial event detector. Accepts coordinates from two sources:
 *
 *   1. Mouse (UI) — automatic, driven by Max mouse events
 *   2. List inlet — explicit [x y] coordinates from any source:
 *        Jitter CV, OSC, Python/OpenCV via udpreceive, MediaPipe, etc.
 *
 * Both input modes share the same hit-test, output, and coord space
 * logic. The source of coordinates does not change the behavior.
 *
 * Intended use (UI mode):
 *   Place a [panel] for visuals. Place [bbox] on top at matching size.
 *   Leave ghost = 1. Wire bbox outlets to your logic.
 *
 * Intended use (CV / data mode):
 *   Send [list x y] into the inlet from any tracking system.
 *   bbox reports enter/exit as the tracked point crosses the boundary.
 *   Example:
 *     [jit.blobs.centroids] -> [bbox]   (Jitter blob tracking)
 *     [udpreceive 9000]     -> [bbox]   (OSC / Python / MediaPipe)
 *
 * Inlets:
 *   0 (left) — list x y : coordinates to test (CV / data mode)
 *
 * Outlets:
 *   0 (left)  — int  : 1 (entered) or 0 (exited)
 *                      edge mode:       fires only on state change
 *                      continuous mode: fires every call while inside
 *   1 (right) — list : x y of last tested point in active coord space
 *
 * Attributes:
 *   ghost       (onoff, default 1)  — invisible in performance, faint in edit
 *   bgcolor     (rgba)              — fill color, used when ghost = 0
 *   bordercolor (rgba)              — border color, used when ghost = 0
 *   borderwidth (float)             — border stroke width
 *   follow      (enum off|inside|both, default off)
 *                                  — motion follower mode (wired up in
 *                                    later phases of development)
 *   dashed      (onoff)             — dashed vs solid border
 *   dashlen     (float)             — dash segment length
 *   dashgap     (float)             — gap between dashes
 *   coordspace  (enum)              — Local | Patcher | Screen
 *   sendname    (symbol)            — name of [receive] to broadcast to
 *   continuous  (onoff, default 0)  — output every frame while inside,
 *                                     not just on enter/exit transitions
 *
 * Build against: max-sdk-base (jbox / t_jgraphics API), Max 9
 * Cross-platform: macOS (Intel/Silicon) and Windows
 */

#include "ext.h"
#include "ext_obex.h"
#include "jpatcher_api.h"
#include "jgraphics.h"
#include "ext_obex_util.h"
#include "xeno_follower.h"

#define BBOX_CLOCK_INTERVAL_MS 16
/* Settling distance threshold for the post-exit ramp-down gate.
 * MUST be 0.0. The emission gate is (still_drifting OR still_moving).
 * Any positive epsilon flips still_drifting to false while residual
 * velocity remains, and because the two thresholds don't cross zero
 * together, the gate can close mid-coast — freezing the follower in
 * place instead of letting it ease to rest. With 0.0 the drift test
 * only clears on exact convergence (which float math never quite
 * reaches mid-coast), so velocity decay drives the stop and the
 * motion coasts smoothly to zero. */
#define BBOX_SETTLE_EPSILON 0.0
/* #define BBOX_DEBUG */

/* =========================================================
   COORDINATE SPACE ENUM
   ========================================================= */

enum {
    BBOX_SPACE_LOCAL   = 0,   /* 0,0 = top-left corner of this object */
    BBOX_SPACE_PATCHER = 1,   /* 0,0 = top-left of the patcher canvas */
    BBOX_SPACE_SCREEN  = 2    /* 0,0 = top-left of the monitor */
};

/* =========================================================
   INPUT MODE ENUM
   bbox only listens to one input source at a time.
   The other source is fully ignored.
   ========================================================= */

enum {
    BBOX_INPUT_LIST  = 0,   /* listen to inlet 0 only, mouse clock stopped */
    BBOX_INPUT_MOUSE = 1    /* listen to mouse only, list inlet ignored   */
};

/* =========================================================
   FOLLOWER SCOPE ENUM
   Controls when the follower runs and outputs.
   Wired up in Phase 3.
   ========================================================= */

enum {
    BBOX_FOLLOW_OFF    = 0,   /* follower fully disabled, clock not running */
    BBOX_FOLLOW_INSIDE = 1,   /* output only when inside, with ramp-down tail */
    BBOX_FOLLOW_BOTH   = 2    /* output always — inside and outside the box */
};

/* =========================================================
   SUB-STRUCTS
   Each sub-struct is owned by exactly one group of methods.
   No method writes outside its own section.
   ========================================================= */

/*
 * Identity — set once in new(), never written again.
 * Read by bbox_output() only.
 */
typedef struct _bbox_identity {
    t_symbol    *sendname;      /* target for named [receive] broadcast */
} t_bbox_identity;

/*
 * Style — written only by attribute setters.
 * Read only by bbox_paint().
 */
typedef struct _bbox_style {
    t_jrgba     bgcolor;        /* fill color + alpha */
    t_jrgba     bordercolor;    /* stroke color + alpha */
    float       border_width;   /* stroke width in points */
    char        dashed;         /* 0 = solid, 1 = dashed border */
    float       dashlen;        /* length of each dash segment */
    float       dashgap;        /* length of gap between dashes */
    char        ghost;          /* 1 = invisible in performance mode.
                                 * Edit mode always shows a faint outline
                                 * regardless of this flag. */
} t_bbox_style;

/*
 * Coord config — written only by coordspace attribute setter and
 * by bbox_int() when an int arrives on inlet 1.
 * Read by bbox_convert_coords(), bbox_hittest(), bbox_tick(),
 * mouse handlers, and bbox_list().
 */
typedef struct _bbox_coordcfg {
    long        space;          /* BBOX_SPACE_LOCAL / PATCHER / SCREEN */
    char        continuous;     /* 0 = edge mode, 1 = continuous mode */
    char        input_mode;     /* BBOX_INPUT_MOUSE (default) or BBOX_INPUT_LIST.
                                 * Switched live by int on inlet 1.
                                 * Determines which input stream is honored;
                                 * the other is fully ignored. */
} t_bbox_coordcfg;

/*
 * Runtime state — written only by bbox_hittest(), bbox_setready(),
 * mouse handlers (last_view only), and bbox_int() (proxy fields only).
 * Read by bbox_output() and the mode-switch code.
 */
typedef struct _bbox_state {
    char        inside;
    char        last_inside;
    char        is_ready;
    double      last_x;            /* last hit-tested point, local space */
    double      last_y;
    double      out_x;             /* last point in user-selected coordspace —
                                        * what outlet 1 reports. Separate from
                                        * last_x/last_y, which stay local for
                                        * hit-testing. */
    double      out_y;
    
    double      raw_target_x;      /* unclamped local target — used by
                                    * FOLLOW_BOTH so the follower can smooth
                                    * the full plane outside the box, not just
                                    * the clamped box edges. */
    double      raw_target_y;
    
    double      last_target_x;     /* most recent input target, local space.
                                    * Written by bbox_hittest after coord convert.
                                    * Read by bbox_follower_tick. */
    double      last_target_y;
    double      last_inside_target_x;  /* last target seen while inside —
                                        * used to ramp down the smoother
                                        * after exit in INSIDE mode */
    double      last_inside_target_y;
    char        has_target;        /* 0 until first input arrives — gates follower */
    t_object    *last_view;
    t_clock     *mouse_clock;
    t_clock     *follower_clock;   /* fires every 16ms when follow != off */
    char        ramp_active;       /* set on exit transition; drives the
                                    * INSIDE-mode ramp-down tail. */
    void        *proxy_inlet;
    long        proxy_inletnum;
} t_bbox_state;

/* =========================================================
   TOP-LEVEL OBJECT STRUCT
   t_jbox MUST be the first member — Max requires this layout.
   ========================================================= */

typedef struct _bbox {
    t_jbox            box;            /* MUST BE FIRST */
    t_bbox_identity   identity;
    t_bbox_style      style;
    t_bbox_coordcfg   coordcfg;
    t_bbox_state      state;
    t_xeno_follower   follower;       /* NEW — motion analysis subsystem */
    long              follow_mode;    /* BBOX_FOLLOW_OFF/INSIDE/BOTH */
    void              *outlet_point;  /* outlet 1: x y list */
    void              *outlet_state;  /* outlet 0: 1/0 int  */
    void              *outlet_follower; /* outlet 2: tagged follower messages */
} t_bbox;

/* =========================================================
   GLOBAL CLASS POINTER AND CACHED SYMBOLS
   ========================================================= */

static t_class  *bbox_class = NULL;

/*
 * Cached symbols — initialized once in ext_main().
 * Avoids repeated gensym() hash lookups in hot paths.
 */
static t_symbol *ps_empty        = NULL;   /* gensym("") */
static t_symbol *ps_int          = NULL;   /* gensym("int") */
static t_symbol *ps_list         = NULL;   /* gensym("list") */
static t_symbol *bbox_ps_locked  = NULL;   /* gensym("locked") — prefixed to avoid SDK collision */

/* =========================================================
   FORWARD DECLARATIONS
   ========================================================= */

/* Lifecycle */
void      *bbox_new             (t_symbol *s, long argc, t_atom *argv);
void       bbox_free            (t_bbox *x);

/* Ready guard */
void       bbox_setready        (t_bbox *x);
void       bbox_restart_mouse_clock(t_bbox *x);
void       bbox_tick            (t_bbox *x);


/* Paint — reads style only, no state side effects */
void       bbox_paint           (t_bbox *x, t_object *view);

/* Mouse — caches view, delegates to bbox_hittest */
void       bbox_mousemove       (t_bbox *x, t_object *view, t_pt pt, long mods);
void       bbox_mousedown       (t_bbox *x, t_object *view, t_pt pt, long mods);
void       bbox_mouseenter      (t_bbox *x, t_object *view, t_pt pt, long mods);
void       bbox_mouseleave      (t_bbox *x, t_object *view, t_pt pt, long mods);

/* List inlet — CV / data input path */
void       bbox_list            (t_bbox *x, t_symbol *s, long argc, t_atom *argv);

/* Int inlet — mode select on inlet 1 (proxy) */
void       bbox_int             (t_bbox *x, long n);

/* Follower output — emits tagged lists on outlet 2 */
void       bbox_output_follower (t_bbox *x, char moving_transitioned);

/* Follower clock callback — fires every 16ms while follow_mode != OFF */
void       bbox_follower_tick   (t_bbox *x);

/* Assist — outlet tooltip strings */
void       bbox_assist          (t_bbox *x, void *b, long m, long a, char *s);

/* Hit-test — only function that writes t_bbox_state */
void       bbox_hittest         (t_bbox *x, t_object *view, double px, double py, double out_x, double out_y);

/* Coordinate conversion — pure, no side effects */
void       bbox_convert_coords  (t_bbox *x, t_object *view,
                                  double raw_x, double raw_y,
                                  double *out_x, double *out_y);

void bbox_restart_follower_clock(t_bbox *x);

/* Output — reads state only, fires outlets and named send */
void       bbox_output          (t_bbox *x);

/* Attribute setter for follow_mode — Phase 3 will start/stop the clock here */
t_max_err  bbox_follow_set      (t_bbox *x, void *attr, long argc, t_atom *argv);

/* Attribute notify */
t_max_err  bbox_notify          (t_bbox *x, t_symbol *s, t_symbol *msg,
                                  void *sender, void *data);

/* =========================================================
   EXT_MAIN — called once when the external loads
   ========================================================= */

void ext_main(void *r)
{
    t_class *c;

    /* Cache symbols once at load time */
    ps_empty        = gensym("");
    ps_int          = gensym("int");
    ps_list         = gensym("list");
    bbox_ps_locked  = gensym("locked");

    c = class_new("bbox",
                  (method)bbox_new,
                  (method)bbox_free,
                  sizeof(t_bbox),
                  0L,
                  A_GIMME, 0);

    c->c_flags |= CLASS_FLAG_NEWDICTIONARY;

    jbox_initclass(c, 0);

    /* --- Methods --- */
    class_addmethod(c, (method)bbox_paint,      "paint",        A_CANT,  0);
    class_addmethod(c, (method)bbox_mousemove,  "mousemove",    A_CANT,  0);
    class_addmethod(c, (method)bbox_mousedown,  "mousedown",    A_CANT,  0);
    class_addmethod(c, (method)bbox_mouseenter, "mouseenter",   A_CANT,  0);
    class_addmethod(c, (method)bbox_mouseleave, "mouseleave",   A_CANT,  0);
    class_addmethod(c, (method)bbox_list,       "list",         A_GIMME, 0);
    class_addmethod(c, (method)bbox_int,        "int",          A_LONG,  0);
    class_addmethod(c, (method)bbox_assist,     "assist",       A_CANT,  0);
    class_addmethod(c, (method)bbox_notify,     "notify",       A_CANT,  0);

    /* --- Attributes: Style --- */
    

    /* --- Attributes: Behavior --- */

    CLASS_ATTR_LONG     (c, "coordspace",   0, t_bbox, coordcfg.space);
    CLASS_ATTR_LABEL    (c, "coordspace",   0, "Coordinate Space");
    CLASS_ATTR_ENUMINDEX(c, "coordspace",   0, "Local Patcher Screen");
    CLASS_ATTR_DEFAULT_SAVE (c, "coordspace",       0, "1");
    CLASS_ATTR_ATTR_PARSE(c, "coordspace", "description", USESYM(symbol), 0,
            "\"Reference frame for the point reported on outlet 1: Local (origin at this box's top-left), Patcher (patcher canvas space), or Screen (absolute monitor pixels). Hit-testing is always local regardless of this setting.\"");
    
    CLASS_ATTR_CHAR     (c, "continuous",   0, t_bbox, coordcfg.continuous);
    CLASS_ATTR_LABEL    (c, "continuous",   0, "Continuous Output");
    CLASS_ATTR_STYLE    (c, "continuous",   0, "onoff");
    CLASS_ATTR_DEFAULT_SAVE (c, "continuous",       0, "1");
    CLASS_ATTR_ATTR_PARSE(c, "continuous", "description", USESYM(symbol), 0,
            "\"When off (edge mode), outlets fire only when the tracked point crosses the boundary. When on, outlets fire every frame while inside, streaming the live position. Use edge mode for triggers and gates; continuous for CV tracking and position-driven modulation.\"");
    
    /*
     * continuous = 0 (default, edge mode):
     *   Output fires only when inside/outside state changes.
     *   Best for: UI triggers, gates, event-driven logic.
     *
     * continuous = 1:
     *   Output fires every time a coordinate is tested, even if
     *   the state has not changed. While inside, outlet 1 streams
     *   the current x y every frame. Outlet 0 still outputs 1.
     *   Best for: CV tracking, modulation, position-driven parameters.
     */

    /* --- Attributes: Communication --- */

    CLASS_ATTR_SYM      (c, "sendname",     0, t_bbox, identity.sendname);
    CLASS_ATTR_LABEL    (c, "sendname",     0, "Send Name");
    CLASS_ATTR_DEFAULT_SAVE (c, "sendname",         0, "");
    CLASS_ATTR_ATTR_PARSE(c, "sendname", "description", USESYM(symbol), 0,
            "\"Name of a [receive] object to broadcast the inside/outside state to, in addition to outlet 0. Leave empty to disable.\"");
    
    /* --- Defaults --- */

    CLASS_ATTR_DEFAULT  (c, "patching_rect",    0, "0. 0. 150. 90.");
    
    /* --- Attributes: Follower --- */

    CLASS_ATTR_LONG     (c, "follow",            0, t_bbox, follow_mode);
    CLASS_ATTR_LABEL    (c, "follow",            0, "Follower Mode");
    CLASS_ATTR_ENUMINDEX(c, "follow",            0, "Off Inside Both");
    CLASS_ATTR_ACCESSORS(c, "follow",            NULL, bbox_follow_set);
    CLASS_ATTR_DEFAULT_SAVE (c, "follow",           0, "0");
    CLASS_ATTR_ATTR_PARSE(c, "follow", "description", USESYM(symbol), 0,
            "\"Motion follower mode. Off disables the follower. Inside runs it only within the region, coasting to a stop on exit. Both runs it everywhere. Drives the tagged pos/vel/accel/angle/moving messages on outlet 2.\"");
    
    CLASS_ATTR_DOUBLE   (c, "catchup",           0, t_bbox, follower.catchup_speed);
    CLASS_ATTR_LABEL    (c, "catchup",           0, "Smoothing (0..1)");
    CLASS_ATTR_FILTER_CLIP(c, "catchup",         0.0, 1.0);
    CLASS_ATTR_DEFAULT_SAVE (c, "catchup",          0, "0.2");
    CLASS_ATTR_ATTR_PARSE(c, "catchup", "description", USESYM(symbol), 0,
            "\"Smoothing factor for the follower, 0 to 1. Lower values track more loosely and lag more; higher values snap to the target faster. Controls how velocity, acceleration, and angle respond.\"");
    
    CLASS_ATTR_DOUBLE   (c, "threshold",         0, t_bbox, follower.movement_threshold);
    CLASS_ATTR_LABEL    (c, "threshold",         0, "Movement Threshold");
    CLASS_ATTR_DEFAULT_SAVE (c, "threshold",        0, "0.4");
    CLASS_ATTR_ATTR_PARSE(c, "threshold", "description", USESYM(symbol), 0,
            "\"Movement magnitude below which the follower is considered stopped. Raise it to ignore small jitter; lower it for finer motion sensitivity.\"");
    
    CLASS_ATTR_LONG     (c, "movingframes",      0, t_bbox, follower.min_moving_frames);
    CLASS_ATTR_LABEL    (c, "movingframes",      0, "Frames Before Moving");
    CLASS_ATTR_DEFAULT_SAVE (c, "movingframes",     0, "5");
    CLASS_ATTR_ATTR_PARSE(c, "movingframes", "description", USESYM(symbol), 0,
            "\"Number of consecutive frames of motion required before the follower flips to moving. Higher values debounce brief twitches.\"");
    
    CLASS_ATTR_LONG     (c, "stoppedframes",     0, t_bbox, follower.min_stopped_frames);
    CLASS_ATTR_LABEL    (c, "stoppedframes",     0, "Frames Before Stopped");
    CLASS_ATTR_DEFAULT_SAVE (c, "stoppedframes",    0, "5");
    CLASS_ATTR_ATTR_PARSE(c, "stoppedframes", "description", USESYM(symbol), 0,
            "\"Number of consecutive still frames required before the follower flips to stopped. Higher values hold the moving state through brief pauses.\"");
    
    class_register(CLASS_BOX, c);
    bbox_class = c;
}

/* =========================================================
   LIFECYCLE
   ========================================================= */

void *bbox_new(t_symbol *s, long argc, t_atom *argv)
{
    t_bbox *x = NULL;
    t_dictionary *d = NULL;

    d = object_dictionaryarg(argc, argv);

    x = (t_bbox *)object_alloc(bbox_class);
    if (!x) return NULL;

    /*
    * Flag combination from Cycling '74's uisimp.c example:
    *   JBOX_DRAWFIRSTIN — render the first inlet (verified: jpatcher_api.h:1698)
    *   JBOX_NODRAWBOX   — suppress default frame so bbox_paint draws solo
    *   JBOX_GROWBOTH    — allow independent X/Y resize
    *   JBOX_DRAWINLAST  — draw inlets after our paint method
    *
    * Inlet visibility behavior:
    *   By default Max draws inlets/outlets ONLY in unlocked (edit) mode.
    *   This is the panel-like behavior: inlet shows while patching,
    *   disappears in performance/locked mode.
    *   To force inlets visible when locked, you would OR in
    *   JBOX_DRAWIOLOCKED (jpatcher_api.h:1729). We do NOT want that.
    */

    /* Initialize follower + follow_mode BEFORE jbox_new so saved
     * dictionary values applied during restore override these,
     * rather than these clobbering the restored values. */
    xeno_follower_init(&x->follower);
    x->follow_mode = BBOX_FOLLOW_OFF;

    long flags = JBOX_DRAWFIRSTIN | JBOX_NODRAWBOX | JBOX_GROWBOTH | JBOX_DRAWINLAST;
    jbox_new(&x->box, flags, argc, argv);
    x->box.b_firstin = (t_object *)x;

    /* Outlets — declared right to left per Max convention */
    x->outlet_follower = outlet_new((t_object *)x, NULL);  /* outlet 2 (rightmost) */
    x->outlet_point    = outlet_new(x, NULL);              /* outlet 1 */
    x->outlet_state    = outlet_new(x, NULL);
    
    /* Coord / behavior defaults */
    x->identity.sendname = ps_empty;
    x->coordcfg.input_mode = BBOX_INPUT_MOUSE;   /* default: UI use */

    /* State — blocked until new() fully settles */
    x->state.inside          = 0;
    x->state.last_inside     = 0;
    x->state.is_ready        = 0;
    x->state.last_x          = 0.0;
    x->state.last_y          = 0.0;
    x->state.out_x           = 0.0;
    x->state.out_y           = 0.0;
    x->state.last_target_x   = 0.0;
    x->state.last_target_y   = 0.0;
    x->state.last_inside_target_x = 0.0;
    x->state.last_inside_target_y = 0.0;
    x->state.has_target      = 0;
    x->state.last_view       = NULL;
    x->state.mouse_clock     = NULL;
    x->state.follower_clock  = NULL;
    x->state.ramp_active     = 0;
    x->state.proxy_inlet     = NULL;
    x->state.proxy_inletnum  = 0;

    /*
     * Create the mode-select inlet (inlet 1).
     * IMPORTANT: proxy_new must be called AFTER outlets are declared.
     * Max creates inlets in reverse order at this point, but stuffloc
     * (&proxy_inletnum) is what proxy_getinlet() reads to identify
     * which inlet fired during a message dispatch.
     */
    x->state.proxy_inlet = proxy_new((t_object *)x, 1, &x->state.proxy_inletnum);

    if (d) attr_dictionary_process(x, d);
    jbox_ready(&x->box);
    
    x->state.mouse_clock    = clock_new(x, (method)bbox_tick);
    x->state.follower_clock = clock_new(x, (method)bbox_follower_tick);
        
    bbox_setready(x);

    /* Start mouse poll only if defaulting to mouse mode */
    if (x->coordcfg.input_mode == BBOX_INPUT_MOUSE) {
        bbox_restart_mouse_clock(x);
    }

    /*
     * Start follower clock if attr_args_process set follow_mode != OFF.
     * Default is OFF, so by default no clock starts. Instances created
     * with @follow inside or @follow both will start the clock here.
     */
    if (x->follow_mode != BBOX_FOLLOW_OFF) {
        bbox_restart_follower_clock(x);
    }

    return x;
}

void bbox_free(t_bbox *x)
{
    x->state.is_ready  = 0;
    x->state.last_view = NULL;
    if (x->state.mouse_clock) {
        clock_unset(x->state.mouse_clock);
        clock_free(x->state.mouse_clock);
        x->state.mouse_clock = NULL;
    }
    if (x->state.follower_clock) {
        clock_unset(x->state.follower_clock);
        clock_free(x->state.follower_clock);
        x->state.follower_clock = NULL;
    }
    if (x->state.proxy_inlet) {
        object_free(x->state.proxy_inlet);
        x->state.proxy_inlet = NULL;
    }
    jbox_free(&x->box);
}

void bbox_restart_follower_clock(t_bbox *x)
{
    if (!x->state.follower_clock)
        return;

    clock_unset(x->state.follower_clock);
    clock_delay(x->state.follower_clock, 16);
}

/* =========================================================
   READY GUARD
   ========================================================= */

void bbox_setready(t_bbox *x)
{
    x->state.is_ready = 1;
}

void bbox_restart_mouse_clock(t_bbox *x)
{
    if (!x->state.mouse_clock)
        return;

    clock_unset(x->state.mouse_clock);
    clock_delay(x->state.mouse_clock,
                BBOX_CLOCK_INTERVAL_MS);
}

void bbox_tick(t_bbox *x)
{
    int       mouse_x = 0;
    int       mouse_y = 0;
    t_object *view;

    if (x->coordcfg.input_mode != BBOX_INPUT_MOUSE) {
        return;
    }

    if (!x->state.last_view) {
        /* Cold start in mouse mode: no mouse event has landed yet, so
         * last_view is still NULL. Acquire the patcherview directly
         * rather than waiting for the user to touch each box — same
         * lazy-acquisition fix used in bbox_list. Without this, stacked
         * boxes stay inert until individually hovered. */
        t_object *patcher = object_attr_getobj((t_object *)x, gensym("patcher"));
        if (patcher) {
            t_object *pv = jpatcher_get_firstview(patcher);
            if (pv) x->state.last_view = pv;
        }
        if (!x->state.last_view) {
            clock_delay(x->state.mouse_clock, 16);
            return;
        }
    }

    jmouse_getposition_global(&mouse_x, &mouse_y);

    /* Only the topmost view under the cursor hit-tests. If another
     * patch is stacked over ours, findpatcherview returns that patch's
     * view and we skip — no leak to the patch underneath. Clock stays
     * alive so we resume the instant our patch is frontmost again. */
    {
        t_object *front_view =
            patcherview_findpatcherview(mouse_x, mouse_y);
        if (front_view && front_view != x->state.last_view) {
            clock_delay(x->state.mouse_clock, 16);
            return;
        }
    }

    view = x->state.last_view;

    if (view) {
        t_rect    obj_rect;
        t_rect    patcher_rect;
        t_object *patcher = object_attr_getobj((t_object *)x, gensym("patcher"));
        double    local_x;
        double    local_y;
        long      saved_space;

        jbox_get_rect_for_view((t_object *)x, view, &obj_rect);
        jpatcher_get_rect(patcher, &patcher_rect);

        /* Convert the global screen mouse point into patcher CANVAS
         * space. This is zoom-aware: at any zoom level the returned
         * point is in the same coordinate system as obj_rect (which
         * jbox_get_rect_for_view already reports in canvas space).
         * The old manual subtraction of patcher_rect.x/y assumed 1:1
         * screen-to-canvas scaling and broke at non-100% zoom. */
        double patcher_x, patcher_y;
        patcherview_screen_to_canvas(view, mouse_x, mouse_y, &patcher_x, &patcher_y);

        local_x = patcher_x - obj_rect.x;
        local_y = patcher_y - obj_rect.y;

        /* Display coordinate in the user-selected space:
         *   Local   — relative to this box's top-left
         *   Patcher — relative to the patcher canvas top-left
         *   Screen  — the raw global mouse position
         * Hit-testing stays local regardless (we pin space to LOCAL
         * for the hittest call, then restore). */
        double disp_x, disp_y;
        switch (x->coordcfg.space) {
            case BBOX_SPACE_LOCAL:
                disp_x = local_x;  disp_y = local_y;
                break;
            case BBOX_SPACE_SCREEN:
                disp_x = (double)mouse_x;  disp_y = (double)mouse_y;
                break;
            case BBOX_SPACE_PATCHER:
            default:
                disp_x = patcher_x;  disp_y = patcher_y;
                break;
        }

        /* Clamp the display point to the box edges, expressed in the
         * same space as disp_x/disp_y. Local: [0, w]. Patcher: the box's
         * canvas position to position+size. Screen: box position offset
         * by the global mouse-vs-patcher delta, then box-sized.
         * Mirrors the local hit-test clamp so outlet 1 never reports a
         * point outside bbox, regardless of coordspace. */
        {
            double min_x, min_y, max_x, max_y;
            switch (x->coordcfg.space) {
                case BBOX_SPACE_LOCAL:
                    min_x = 0.0;            min_y = 0.0;
                    max_x = obj_rect.width; max_y = obj_rect.height;
                    break;
                case BBOX_SPACE_SCREEN:
                    /* Box origin in screen space = patcher-space box origin
                     * plus the (global mouse − patcher-space mouse) offset. */
                    min_x = obj_rect.x + ((double)mouse_x - patcher_x);
                    min_y = obj_rect.y + ((double)mouse_y - patcher_y);
                    max_x = min_x + obj_rect.width;
                    max_y = min_y + obj_rect.height;
                    break;
                case BBOX_SPACE_PATCHER:
                default:
                    min_x = obj_rect.x;                   min_y = obj_rect.y;
                    max_x = obj_rect.x + obj_rect.width;  max_y = obj_rect.y + obj_rect.height;
                    break;
            }

            if (disp_x < min_x) disp_x = min_x;
            else if (disp_x > max_x) disp_x = max_x;
            if (disp_y < min_y) disp_y = min_y;
            else if (disp_y > max_y) disp_y = max_y;
        }

        saved_space = x->coordcfg.space;
        x->coordcfg.space = BBOX_SPACE_LOCAL;
        bbox_hittest(x, view, local_x, local_y, disp_x, disp_y);
        x->coordcfg.space = saved_space;
    }

    if (x->state.mouse_clock) {
        clock_delay(x->state.mouse_clock, 16);
    }
}

/* =========================================================
   PAINT
   Reads style and patcher locked state.
   Never touches t_bbox_state or t_bbox_coordcfg.
   ========================================================= */

void bbox_paint(t_bbox *x, t_object *view)
{
    t_rect rect;
    jbox_get_rect_for_view((t_object *)x, view, &rect);
    t_jgraphics *g = (t_jgraphics *)patcherview_get_jgraphics(view);

    /* Locked (performance): fully invisible. */
    if (patcherview_get_locked(view)) return;

    /* Unlocked (edit): faint grey dashed locator outline so the user
     * can find, select, and resize the object. */
    t_jrgba edit_color    = { 0.6, 0.6, 0.6, 0.5 };
    double  edit_dashes[] = { 5.0, 4.0 };

    jgraphics_set_source_jrgba(g, &edit_color);
    jgraphics_set_line_width(g, 1.0);
    jgraphics_set_dash(g, edit_dashes, 2, 0.0);
    jgraphics_rectangle(g, 0.5, 0.5, rect.width - 1.0, rect.height - 1.0);
    jgraphics_stroke(g);
}

/* =========================================================
   COORDINATE CONVERSION — INPUT ADAPTER
   Converts any input coordinate to LOCAL object space.
   (0,0) = top-left of this object. Always.

   coordspace controls what the USER SEES in the outlets,
   not what is used for hit-testing. The hit-test always
   runs in local space against (0, 0, width, height).

   Mouse events from Max arrive in patcher space.
   List/CV input arrives in whatever space the user configured.
   Both are normalized to local here before hittest sees them.
   ========================================================= */

void bbox_convert_coords(t_bbox *x, t_object *view,
                          double raw_x, double raw_y,
                          double *out_x, double *out_y)
{
    if (!view) {
        /* No view — pass through as-is, hittest will use patching_rect */
        *out_x = raw_x;
        *out_y = raw_y;
        return;
    }

    t_rect obj_rect;
    jbox_get_rect_for_view((t_object *)x, view, &obj_rect);

    switch (x->coordcfg.space) {

        case BBOX_SPACE_LOCAL:
            /*
             * Input is already in local space (relative to object origin).
             * Mouse events from Max arrive here directly.
             */
            *out_x = raw_x;
            *out_y = raw_y;
            break;

        case BBOX_SPACE_PATCHER:
            /*
             * Input is in patcher space — subtract object origin
             * to convert to local.
             */
            *out_x = raw_x - obj_rect.x;
            *out_y = raw_y - obj_rect.y;
            break;

        case BBOX_SPACE_SCREEN: {
            /*
             * Input is in screen space — subtract screen origin of
             * object to convert to local. Best-effort via topview.
             * NOTE: requires mouse interaction to have fired first.
             */
            t_object *topview = patcherview_get_topview(view);
            t_rect screen_rect;
            jbox_get_rect_for_view(topview, view, &screen_rect);
            *out_x = raw_x - screen_rect.x - obj_rect.x;
            *out_y = raw_y - screen_rect.y - obj_rect.y;
            break;
        }

        default:
            *out_x = raw_x - obj_rect.x;
            *out_y = raw_y - obj_rect.y;
            break;
    }
}

/* =========================================================
   HIT-TEST
   The ONLY function that writes to t_bbox_state.
   Always operates in LOCAL space: rect = (0, 0, width, height).
   bbox_convert_coords normalizes the input point to local first.
   No coordinate space switching here — that was the bug.
   ========================================================= */

void bbox_hittest(t_bbox *x, t_object *view, double px, double py,
                  double out_x, double out_y)
{
    if (!x->state.is_ready) return;

    /* Resolve a usable view. Callers may pass NULL (list mode) or run
     * before any mouse event has cached one. Acquire the patcherview
     * directly so hit-testing always has a real rect to measure
     * against — this is what lets us drop the unreliable
     * jbox_get_patching_rect fallback below. */
    t_object *active_view = view ? view : x->state.last_view;
    if (!active_view) {
        t_object *patcher = object_attr_getobj((t_object *)x, gensym("patcher"));
        if (patcher) {
            t_object *pv = jpatcher_get_firstview(patcher);
            if (pv) {
                active_view = pv;
                x->state.last_view = pv;
            }
        }
    }
    /*
     * Convert input point to local space.
     * After this, (cx, cy) is relative to this object's top-left corner.
     */
    double cx, cy;
    bbox_convert_coords(x, active_view, px, py, &cx, &cy);
    
    //    cx = px;
    //    cy = py;
    
    /*
     * Hit-test rect is always local: (0, 0, width, height).
     * Get dimensions from the live view rect if available,
     * fall back to patching_rect for early CV input.
     */
    double rw, rh;
    
    if (!active_view) return;   /* no view available — cannot hit-test safely */

    t_rect obj_rect;
    jbox_get_rect_for_view((t_object *)x, active_view, &obj_rect);
    rw = obj_rect.width;
    rh = obj_rect.height;
    
    /* Point-in-rect: local origin is always (0, 0) */
    char now_inside = (cx >= 0.0 && cx < rw &&
                           cy >= 0.0 && cy < rh) ? 1 : 0;

    /* Stash the true unclamped point for FOLLOW_BOTH smoothing. */
    x->state.raw_target_x = cx;
    x->state.raw_target_y = cy;

    if (cx < 0.0)
        cx = 0.0;
    else if (cx > rw)
        cx = rw;

    if (cy < 0.0)
        cy = 0.0;
    else if (cy > rh)
        cy = rh;
    
    x->state.last_x = cx;
    x->state.last_y = cy;
    x->state.out_x = out_x;
    x->state.out_y = out_y;
    x->state.inside = now_inside;
    
    char was_inside = x->state.last_inside;

    /* ================================
       EXIT TRANSITION HANDLER
       ================================ */
    if (was_inside && !now_inside) {

        /*
         * Freeze the LAST LIVE TARGET,
         * not the current smoothed follower position.
         *
         * This preserves residual velocity so the
         * smoother can naturally coast down.
         */
        x->state.last_inside_target_x = x->state.last_target_x;
        x->state.last_inside_target_y = x->state.last_target_y;

        x->state.ramp_active = 1;
    }

    /*
     * Record this point as the follower's target. The follower clock
     * (running independently) will pick it up on its next tick.
     * has_target gates the very first follower tick to avoid spurious
     * output before any real input has arrived.
     */
    /*
     * IMPORTANT:
     * In FOLLOW_INSIDE mode, once we leave the box we DO NOT
     * continue feeding outside coordinates into the follower.
     *
     * Otherwise the smoother keeps chasing the cursor outside
     * the region and never truly ramps down.
     *
     * FOLLOW_BOTH intentionally keeps updating everywhere.
     */

    /*
     * Allow ONE final target update on exit transition
     * so the follower preserves outgoing momentum.
     */
    if (x->follow_mode == BBOX_FOLLOW_BOTH ||
        now_inside ||
        (was_inside && !now_inside)) {

        x->state.last_target_x = cx;
        x->state.last_target_y = cy;
    }

    x->state.has_target = 1;

    /*
     * On entry into the box, clear ramp_active. We're inside again —
     * if the user later exits, a fresh tail will start. In BOTH mode
     * ramp_active is unused; this assignment is harmless there.
     */
    if (now_inside) {
        x->state.ramp_active = 0;
    }

    if (x->coordcfg.continuous) {
        if (now_inside) {
            x->state.last_inside = 1;
            bbox_output(x);
        } else if (x->state.last_inside) {
            x->state.last_inside = 0;
            bbox_output(x);
        }
    } else {
        if (x->state.inside != x->state.last_inside) {
            x->state.last_inside = x->state.inside;
            bbox_output(x);
        }
    }
}

/* =========================================================
   MOUSE HANDLERS
   Cache the view on every call so list/CV input can use it.
   Delegate all state work to bbox_hittest.
   ========================================================= */

void bbox_mousemove(t_bbox *x, t_object *view, t_pt pt, long mods)
{
    if (!x->state.is_ready) return;
    if (x->coordcfg.input_mode != BBOX_INPUT_MOUSE) return;
    x->state.last_view = view;
}

void bbox_mouseenter(t_bbox *x, t_object *view, t_pt pt, long mods)
{
    if (!x->state.is_ready) return;
    if (x->coordcfg.input_mode != BBOX_INPUT_MOUSE) return;
    x->state.last_view = view;
}

void bbox_mousedown(t_bbox *x, t_object *view, t_pt pt, long mods)
{
    if (!x->state.is_ready) return;
    if (x->coordcfg.input_mode != BBOX_INPUT_MOUSE) return;
    x->state.last_view = view;
}

void bbox_mouseleave(t_bbox *x, t_object *view, t_pt pt, long mods)
{
    if (!x->state.is_ready) return;
    if (x->coordcfg.input_mode != BBOX_INPUT_MOUSE) return;
    x->state.last_view = view;
}


/* =========================================================
   LIST INLET — CV / DATA INPUT PATH
   Accepts [list x y] from any external source:
     Jitter CV, OSC, Python/OpenCV, MediaPipe, etc.

   Uses the cached last_view from mouse events for coordinate
   space conversion. If no mouse event has fired yet, falls
   back to patching_rect (see bbox_hittest).

   Coordinate interpretation:
     coordspace = Local   → coords relative to bbox top-left
     coordspace = Patcher → coords in patcher canvas space
     coordspace = Screen  → coords in screen space (best-effort)

   For CV pipelines, Patcher space is usually most natural:
   normalize your tracking output to match the patcher size.
   ========================================================= */

void bbox_list(t_bbox *x, t_symbol *s, long argc, t_atom *argv)
{
    if (!x->state.is_ready) return;
    if (x->coordcfg.input_mode != BBOX_INPUT_LIST) return;
    if (argc < 2) return;

    /* List mode may run before any mouse event has set last_view —
     * e.g. a freshly-loaded patch driven straight from a pictslider.
     * Without a view, coordinate conversion and rect lookup fall back
     * to the unreliable patching_rect path. Acquire the object's
     * patcherview directly (jpatcher_api.h:498) so list input works
     * on the very first message, no mouse pass required. */
    if (!x->state.last_view) {
        t_object *patcher = object_attr_getobj((t_object *)x, gensym("patcher"));
        if (patcher) {
            t_object *pv = jpatcher_get_firstview(patcher);
            if (pv) x->state.last_view = pv;
        }
    }

    double px = atom_getfloat(argv);
    double py = atom_getfloat(argv + 1);

    /* In list mode the input already arrives in the selected coordspace,
     * so the display value is the raw input echoed back. Hit-testing
     * converts to local internally via bbox_convert_coords. */
    bbox_hittest(x, NULL, px, py, px, py);
}

/* =========================================================
   INT INLET — MODE SELECT (INLET 1)
   Ints on inlet 0 are ignored (list path is bbox_list).
   Ints on inlet 1:  1 → mouse mode,  0 → list mode.
   ========================================================= */

void bbox_int(t_bbox *x, long n)
{
    long inlet;
    char new_mode;

    if (!x->state.is_ready) return;

    inlet = proxy_getinlet((t_object *)x);
    if (inlet != 1) return;

    new_mode = n ? BBOX_INPUT_MOUSE : BBOX_INPUT_LIST;
    if (new_mode == x->coordcfg.input_mode) return;

    x->coordcfg.input_mode = new_mode;

    /* Reset hit state so stale inside/outside doesn't leak across modes */
    x->state.inside      = 0;
    x->state.last_inside = 0;

    if (new_mode == BBOX_INPUT_MOUSE) {
        if (x->state.mouse_clock) {
            bbox_restart_mouse_clock(x);
        }
    } else {
        if (x->state.mouse_clock) {
            clock_unset(x->state.mouse_clock);
        }
    }
}

/* =========================================================
   OUTPUT
   Reads t_bbox_state and t_bbox_identity only.
   Never writes to any sub-struct.
   Fires both outlets then optional named send.
   ========================================================= */

void bbox_output(t_bbox *x)
{
    if (!x->state.is_ready) return;

    /*
     * Fire right outlet first, then left.
     * Downstream logic triggered by outlet 0 will already have
     * updated coords from outlet 1 available.
     */

    /* Outlet 1 (right): x y point as a list */
    t_atom coords[2];
    atom_setfloat(coords,     x->state.out_x);
    atom_setfloat(coords + 1, x->state.out_y);
    outlet_list(x->outlet_point, ps_list, 2, coords);

    /* Outlet 0 (left): inside/outside as int */
    outlet_int(x->outlet_state, (long)x->state.inside);

    /*
     * Named send — uses Max's internal symbol binding layer.
     * s_thing is set by [receive] when it binds to this symbol.
     * Max handles fan-out internally — multiple [receive] objects
     * with the same name all receive the message.
     * Same mechanism [send] uses internally.
     */
    if (x->identity.sendname != ps_empty &&
        x->identity.sendname->s_thing) {
        t_atom a;
        atom_setlong(&a, (long)x->state.inside);
        typedmess(x->identity.sendname->s_thing, ps_int, 1, &a);
    }
}

/* =========================================================
   FOLLOWER OUTPUT
   Emits tagged messages on outlet 2 for downstream [route].

   In CONTINUOUS mode: caller fires this every tick while inside.
     Emits: [pos x y]  [vel vx vy]  [accel ax ay]  [angle rad]
     and   [moving 0/1] only when the moving flag transitioned.

   In EDGE mode: caller fires this only when moving transitions.
     Emits: [moving 0/1] plus a single snapshot of pos/vel/accel/angle
     at the transition point, so downstream can react with full context.

   Caller must check follower.enabled before invoking? — no, we check
   here. Single source of truth. Cheap branch.
   ========================================================= */

void bbox_output_follower(t_bbox *x, char moving_transitioned)
{
    t_atom a[2];
    t_xeno_follower *f = &x->follower;

    if (!x->state.is_ready) return;

    /* pos — clamped to box dimensions so output never reports
     * coordinates outside the bounding rect. Use jbox_get_rect_for_view
     * when a view is cached (correct for jbox objects per the SDK
     * header warning at jpatcher_api.h:215); fall back to patching_rect
     * only when no view exists yet. Internal vel/accel remain derived
     * from the un-clamped smoother. */
    {
        double clamped_x = f->pos_x;
        double clamped_y = f->pos_y;
        t_rect rect;

        if (x->state.last_view) {
            jbox_get_rect_for_view((t_object *)x, x->state.last_view, &rect);
        } else {
            jbox_get_patching_rect((t_object *)&x->box, &rect);
        }

        /* In BOTH mode the follower tracks the full plane, so report
         * the true smoothed position uncllamped. Other modes stay
         * clamped to the box so outlet 0/follower never report outside. */
        if (x->follow_mode != BBOX_FOLLOW_BOTH) {
            if (clamped_x < 0.0)         clamped_x = 0.0;
            if (clamped_x > rect.width)  clamped_x = rect.width;
            if (clamped_y < 0.0)         clamped_y = 0.0;
            if (clamped_y > rect.height) clamped_y = rect.height;
        }

        double disp_x = clamped_x;
        double disp_y = clamped_y;

        if (x->state.last_view) {
            t_object *patcher = object_attr_getobj((t_object *)x, gensym("patcher"));
            t_rect    obj_rect;
            jbox_get_rect_for_view((t_object *)x, x->state.last_view, &obj_rect);

            if (x->coordcfg.space == BBOX_SPACE_PATCHER) {
                disp_x = clamped_x + obj_rect.x;
                disp_y = clamped_y + obj_rect.y;
            } else if (x->coordcfg.space == BBOX_SPACE_SCREEN) {
                t_rect patcher_rect;
                jpatcher_get_rect(patcher, &patcher_rect);
                disp_x = clamped_x + obj_rect.x + patcher_rect.x;
                disp_y = clamped_y + obj_rect.y + patcher_rect.y;
            }
        }

        atom_setfloat(a,     disp_x);
        atom_setfloat(a + 1, disp_y);
        outlet_anything(x->outlet_follower, gensym("pos"), 2, a);
    }

    /* vel */
    atom_setfloat(a,     f->vel_x);
    atom_setfloat(a + 1, f->vel_y);
    outlet_anything(x->outlet_follower, gensym("vel"), 2, a);

    /* accel */
    atom_setfloat(a,     f->accel_x);
    atom_setfloat(a + 1, f->accel_y);
    outlet_anything(x->outlet_follower, gensym("accel"), 2, a);

    /* angle */
    atom_setfloat(a, f->angle);
    outlet_anything(x->outlet_follower, gensym("angle"), 1, a);

    /* moving — only on transition */
    if (moving_transitioned) {
        atom_setlong(a, (long)f->moving);
        outlet_anything(x->outlet_follower, gensym("moving"), 1, a);
    }
}

/* =========================================================
   FOLLOWER CLOCK CALLBACK
   Fires every 16ms while follow_mode != OFF.
   Drives xeno_follower_update at a steady rate regardless of
   input source, so list-mode behaves the same as mouse-mode.

   PHASE 3: simple version — outputs whenever follow is active,
   regardless of inside/outside. Phase 4 will add scope gating
   and the ramp-down tail.
   ========================================================= */

void bbox_follower_tick(t_bbox *x)
{
    char moving_transitioned;

    if (!x->state.is_ready) {
        goto reschedule;
    }

    if (x->follow_mode == BBOX_FOLLOW_OFF) {
        /* Mode was switched to OFF — stop and don't reschedule */
        return;
    }

    if (!x->state.has_target) {
        /* No input has arrived yet — don't update from a fake (0,0) */
        goto reschedule;
    }

    /*
     * Target selection:
     *   BOTH                 — always feed the live target.
     *   INSIDE while inside  — feed the live target; cache it as the
     *                          frozen ramp-down anchor.
     *   INSIDE while outside — feed the cached frozen target so the
     *                          smoother naturally decays to a stop
     *                          (vel/accel ramp to zero) without
     *                          chasing the cursor outside the box.
     */
    {
        double tx, ty;

        if (x->follow_mode == BBOX_FOLLOW_BOTH) {
                tx = x->state.raw_target_x;
                ty = x->state.raw_target_y;
            } else if (x->state.inside) {
            tx = x->state.last_target_x;
            ty = x->state.last_target_y;
            x->state.last_inside_target_x = tx;
            x->state.last_inside_target_y = ty;
        } else {
            tx = x->state.last_inside_target_x;
            ty = x->state.last_inside_target_y;
        }

        moving_transitioned = xeno_follower_update(&x->follower, tx, ty);
    }

    /*
     * Emission gate:
     *   BOTH or INSIDE-while-inside — always emit.
     *   INSIDE while outside        — emit until the smoother has
     *                                  converged on the frozen target
     *                                  (sub-pixel drift AND velocity
     *                                  below movement_threshold). Once
     *                                  settled, stay silent until
     *                                  re-entry.
     */
    {
        char should_emit;

        if (x->follow_mode == BBOX_FOLLOW_BOTH || x->state.inside) {
            should_emit = 1;
        } else {
            char still_drifting = xeno_follower_settling(&x->follower,
                                                          x->state.last_inside_target_x,
                                                          x->state.last_inside_target_y,
                                                            BBOX_SETTLE_EPSILON);
            char still_moving   = xeno_follower_above_threshold(&x->follower);
            should_emit = (still_drifting || still_moving) ? 1 : 0;
        }

        if (should_emit) {
            bbox_output_follower(x, moving_transitioned);
        }
    }

reschedule:
    if (x->state.follower_clock && x->follow_mode != BBOX_FOLLOW_OFF) {
        bbox_restart_follower_clock(x);
    }
}

/* =========================================================
   FOLLOW ATTRIBUTE SETTER
   Clamps the mode to valid range, stores it, and starts or
   stops the follower clock on OFF <-> active transitions.
   ========================================================= */

t_max_err bbox_follow_set(t_bbox *x, void *attr, long argc, t_atom *argv)
{
    long new_mode;
    long old_mode;

    if (argc < 1 || !argv) return MAX_ERR_NONE;

    new_mode = atom_getlong(argv);

    /* Clamp to valid range */
    if (new_mode < BBOX_FOLLOW_OFF)  new_mode = BBOX_FOLLOW_OFF;
    if (new_mode > BBOX_FOLLOW_BOTH) new_mode = BBOX_FOLLOW_BOTH;

    old_mode = x->follow_mode;
    x->follow_mode = new_mode;

    if (old_mode == new_mode) return MAX_ERR_NONE;

    /*
     * Clock transitions:
     *   OFF -> INSIDE/BOTH : start the clock, reset follower runtime state
     *   INSIDE/BOTH -> OFF : stop the clock
     *   INSIDE <-> BOTH    : no clock change
     */
    if (old_mode == BBOX_FOLLOW_OFF && new_mode != BBOX_FOLLOW_OFF) {
        if (x->state.follower_clock && x->state.is_ready) {
            /* Zero runtime state, preserve user-set config (catchup, threshold, etc) */
            x->follower.pos_x = x->follower.pos_y = 0.0;
            x->follower.prev_x = x->follower.prev_y = 0.0;
            x->follower.vel_x = x->follower.vel_y = 0.0;
            x->follower.prev_vel_x = x->follower.prev_vel_y = 0.0;
            x->follower.accel_x = x->follower.accel_y = 0.0;
            x->follower.angle = 0.0;
            x->follower.moving_frames = 0;
            x->follower.stopped_frames = 0;
            x->follower.moving = 0;
            x->follower.last_moving = 0;
            x->state.has_target = 0;
            x->state.last_inside_target_x = 0.0;
            x->state.last_inside_target_y = 0.0;
            x->state.ramp_active = 0;
            bbox_restart_follower_clock(x);
        }
    } else if (old_mode != BBOX_FOLLOW_OFF && new_mode == BBOX_FOLLOW_OFF) {
        if (x->state.follower_clock) {
            clock_unset(x->state.follower_clock);
        }
        x->state.ramp_active = 0;
    }

    return MAX_ERR_NONE;
}

/* =========================================================
   ASSIST
   Outlet tooltip strings shown in edit mode.
   ========================================================= */

void bbox_assist(t_bbox *x, void *b, long m, long a, char *s)
{
    if (m == ASSIST_INLET) {
        switch (a) {
            case 0: strncpy(s, "list x y: coordinates to test (list mode)", 256); break;
            case 1: strncpy(s, "int: 1 = mouse mode, 0 = list mode", 256); break;
        }
    } else if (m == ASSIST_OUTLET) {
        switch (a) {
            case 0: strncpy(s, "Enter/Exit (int: 1 = inside, 0 = outside)", 256); break;
            case 1: strncpy(s, "Last point (list: x y)", 256); break;
            case 2: strncpy(s, "Follower (tagged: pos / vel / accel / angle / moving)", 256); break;
        }
    }
}

/* =========================================================
   ATTRIBUTE NOTIFY
   attr_modified — inspector attribute changed
   rect_changed  — object resized
   ========================================================= */

t_max_err bbox_notify(t_bbox *x, t_symbol *s, t_symbol *msg,
                       void *sender, void *data)
{
    if (msg == gensym("rect_changed")) {
        jbox_redraw(&x->box);
    }
    return jbox_notify(&x->box, s, msg, sender, data);
}
