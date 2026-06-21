#pragma once

typedef struct _xeno_follower {
    double  catchup_speed;
    double  movement_threshold;
    long    min_moving_frames;
    long    min_stopped_frames;

    double  pos_x,  pos_y;
    double  prev_x, prev_y;
    double  vel_x,  vel_y;
    double  prev_vel_x, prev_vel_y;
    double  accel_x, accel_y;
    double  angle;
    long    moving_frames;
    long    stopped_frames;
    char    moving;

    char    last_moving;
} t_xeno_follower;

void xeno_follower_init(t_xeno_follower *f);
void xeno_follower_freeze(t_xeno_follower *f);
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
