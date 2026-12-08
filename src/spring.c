#include "server.h"
#include <math.h>

void swm_spring_init(struct swm_spring *s, double initial_pos,
                     double stiffness, double damping_ratio, double epsilon) {
    s->pos = initial_pos;
    s->vel = 0.0;
    s->target = initial_pos;
    s->stiffness = stiffness > 1.0 ? stiffness : 800.0;
    s->damping_ratio = damping_ratio > 0.05 ? damping_ratio : 1.0;
    s->epsilon = epsilon > 1e-6 ? epsilon : 0.0001;
    s->active = false;
}

void swm_spring_set_target(struct swm_spring *s, double target) {
    s->target = target;
    if (fabs(s->pos - s->target) > s->epsilon || fabs(s->vel) > s->epsilon) {
        s->active = true;
    } else {
        s->pos = target;
        s->vel = 0.0;
        s->active = false;
    }
}

void swm_spring_impulse(struct swm_spring *s, double delta_pos, double vel) {
    s->pos += delta_pos;
    s->vel = vel;
    s->active = true;
}

void swm_spring_snap(struct swm_spring *s, double pos) {
    s->pos = pos;
    s->target = pos;
    s->vel = 0.0;
    s->active = false;
}

/*
 * Closed-form analytical solution for damped harmonic oscillator:
 *   x'' + 2 * zeta * omega * x' + omega^2 * x = 0
 * where x = pos - target, omega = sqrt(stiffness), zeta = damping_ratio.
 *
 * Unconditionally stable for any dt > 0 and preserves instantaneous velocity
 * across mid-flight target changes and trackpad/wheel momentum handoffs.
 */
bool swm_spring_step(struct swm_spring *s, double dt) {
    if (!s->active) {
        return false;
    }
    if (dt <= 0.0) {
        return true;
    }
    if (dt > 0.1) {
        dt = 0.1; /* Guard against large pause spikes */
    }

    double x0 = s->pos - s->target;
    double v0 = s->vel;
    double omega = sqrt(s->stiffness);
    double zeta = s->damping_ratio;

    double x, v;

    if (fabs(zeta - 1.0) < 1e-4) {
        /* Critically damped: fastest settle without overshoot */
        double e = exp(-omega * dt);
        double c1 = x0;
        double c2 = v0 + omega * x0;
        x = (c1 + c2 * dt) * e;
        v = (c2 - omega * (c1 + c2 * dt)) * e;
    } else if (zeta < 1.0) {
        /* Underdamped: tactile elastic overshoot */
        double wd = omega * sqrt(1.0 - zeta * zeta);
        double e = exp(-zeta * omega * dt);
        double cos_wt = cos(wd * dt);
        double sin_wt = sin(wd * dt);
        double c1 = x0;
        double c2 = (v0 + zeta * omega * x0) / wd;
        x = e * (c1 * cos_wt + c2 * sin_wt);
        v = e * ((c2 * wd - c1 * zeta * omega) * cos_wt -
                 (c1 * wd + c2 * zeta * omega) * sin_wt);
    } else {
        /* Overdamped */
        double sq = sqrt(zeta * zeta - 1.0);
        double r1 = -omega * (zeta - sq);
        double r2 = -omega * (zeta + sq);
        double c2 = (v0 - r1 * x0) / (r2 - r1);
        double c1 = x0 - c2;
        double e1 = exp(r1 * dt);
        double e2 = exp(r2 * dt);
        x = c1 * e1 + c2 * e2;
        v = c1 * r1 * e1 + c2 * r2 * e2;
    }

    if (fabs(x) <= s->epsilon && fabs(v) <= s->epsilon * omega) {
        s->pos = s->target;
        s->vel = 0.0;
        s->active = false;
        return false;
    }

    s->pos = s->target + x;
    s->vel = v;
    return true;
}
