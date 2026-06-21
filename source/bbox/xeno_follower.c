#include "xeno_follower.h"
#include <math.h>

void xeno_follower_init(t_xeno_follower *f)
{
    f->catchup_speed      = 0.2;
    f->movement_threshold = 0.4;
    f->min_moving_frames  = 5;
    f->min_stopped_frames = 5;

    f->pos_x = f->pos_y = 0.0;
    f->prev_x = f->prev_y = 0.0;
    f->vel_x = f->vel_y = 0.0;
    f->prev_vel_x = f->prev_vel_y = 0.0;
    f->accel_x = f->accel_y = 0.0;
    f->angle = 0.0;

    f->moving_frames  = 0;
    f->stopped_frames = 0;
    f->moving         = 0;
    f->last_moving    = 0;
}

void xeno_follower_freeze(t_xeno_follower *f)
{
    /*
     * Collapse all temporal state so the follower becomes
     * completely motionless immediately.
     */

    f->prev_x = f->pos_x;
    f->prev_y = f->pos_y;

    f->vel_x = 0.0;
    f->vel_y = 0.0;

    f->prev_vel_x = 0.0;
    f->prev_vel_y = 0.0;

    f->accel_x = 0.0;
    f->accel_y = 0.0;

    f->moving_frames  = 0;
    f->stopped_frames = 0;

    f->moving      = 0;
    f->last_moving = 0;
}

char xeno_follower_update(t_xeno_follower *f, double tx, double ty)
{
    double speed;
    char   transitioned;

    f->prev_x = f->pos_x;
    f->prev_y = f->pos_y;

    f->pos_x = f->catchup_speed * tx + (1.0 - f->catchup_speed) * f->pos_x;
    f->pos_y = f->catchup_speed * ty + (1.0 - f->catchup_speed) * f->pos_y;

    f->vel_x = f->pos_x - f->prev_x;
    f->vel_y = f->pos_y - f->prev_y;

    f->accel_x = f->vel_x - f->prev_vel_x;
    f->accel_y = f->vel_y - f->prev_vel_y;

    f->prev_vel_x = f->vel_x;
    f->prev_vel_y = f->vel_y;

    if (f->accel_x != f->accel_x) f->accel_x = 0.0;
    if (f->accel_y != f->accel_y) f->accel_y = 0.0;

    speed = sqrt(f->vel_x * f->vel_x + f->vel_y * f->vel_y);

    if (speed > f->movement_threshold) {
        f->moving_frames++;
        f->stopped_frames = 0;
    } else {
        f->stopped_frames++;
        f->moving_frames = 0;
    }

    if (f->moving_frames  > f->min_moving_frames)  f->moving = 1;
    if (f->stopped_frames > f->min_stopped_frames) f->moving = 0;
    
    /* Gate angle on the moving flag. atan2 is magnitude-independent,
     * so a residual decaying velocity still reports a full direction
     * long after position has visibly come to rest. Updating angle
     * only while moving means it holds its last value once motion
     * stops, instead of faithfully tracking the direction of noise
     * during the long exponential tail. */
    if (f->moving)
        f->angle = atan2(f->vel_y, f->vel_x);
    else
        f->angle = 0.0;

    transitioned = (f->moving != f->last_moving) ? 1 : 0;
    f->last_moving = f->moving;

    return transitioned;
}

char xeno_follower_above_threshold(const t_xeno_follower *f)
{
    double speed = sqrt(f->vel_x * f->vel_x + f->vel_y * f->vel_y);
    return (speed > f->movement_threshold) ? 1 : 0;
}

char xeno_follower_settling(const t_xeno_follower *f,
                             double target_x, double target_y,
                             double epsilon)
{
    double dx = target_x - f->pos_x;
    double dy = target_y - f->pos_y;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    return (dx > epsilon || dy > epsilon) ? 1 : 0;
}
