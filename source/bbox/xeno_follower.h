/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 JD Clemon Lee Meredith
 */

#pragma once

typedef struct _xeno_follower {
    /* --- Config (user-set via bbox attributes, persists across ticks) --- */
    double  catchup_speed;        /* smoothing factor 0..1; higher snaps faster */
    double  movement_threshold;   /* velocity magnitude below which = stopped */
    long    min_moving_frames;    /* consecutive moving frames before moving flips on */
    long    min_stopped_frames;   /* consecutive still frames before moving flips off */

    /* --- Runtime state (recomputed every update) --- */
    double  pos_x,  pos_y;        /* current smoothed position */
    double  prev_x, prev_y;       /* position last tick — source of velocity */
    double  vel_x,  vel_y;        /* current velocity */
    double  prev_vel_x, prev_vel_y; /* velocity last tick — source of acceleration */
    double  accel_x, accel_y;     /* current acceleration */
    double  angle;                /* direction of travel, radians */
    long    moving_frames;        /* running count of consecutive moving frames */
    long    stopped_frames;       /* running count of consecutive still frames */
    char    moving;               /* debounced moving/stopped flag */
    char    last_moving;          /* moving flag last tick — for transition detection */
} t_xeno_follower;

void xeno_follower_init(t_xeno_follower *f);

/*
* Advances the smoother one tick toward (target_x, target_y), updating
* position, velocity, acceleration, angle, and the debounced moving flag.
* Returns 1 if the moving flag changed state this tick, 0 otherwise.
*/
char xeno_follower_update(t_xeno_follower *f, double target_x, double target_y);

/*
 * Returns 1 if current velocity magnitude is at or above movement_threshold.
 * Used by bbox to decide when to stop the ramp-down tail after exit.
 */
char xeno_follower_above_threshold(const t_xeno_follower *f);
/*
 * Returns 1 if the internal smoothed position differs from the most
 * recent target by more than `epsilon` in either axis. Used by bbox
 * to decide when the smoother is still doing meaningful work.
 */
char xeno_follower_settling(const t_xeno_follower *f,
                             double target_x, double target_y,
                             double epsilon);
