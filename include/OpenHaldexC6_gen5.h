#pragma once

// ---------------------------------------------------------------------------
// OpenHaldex-C6 Gen 5 edition (github.com/kamnur32/OpenHaldex-C6, branch gen5)
//
// One unit (Gen 5 0CQ), one built-in map, plug and play. The rest of the code is
// the upstream OpenHaldex-C6 (Forbes Automotive, MIT); everything this edition
// changes is either defined here or marked "Gen5 edition" where it is used.
// ---------------------------------------------------------------------------

#define GEN5_EDITION 1

// The only generation this build runs: Gen 5 0CQ (MQB). Saved settings from any
// other build are moved to it at boot, and nothing can pick another one.
#define GEN5_GENERATION 50

// Revision of the defaults below. A unit whose saved "g5ed" is lower gets them
// installed once at boot (map, Expert mode, sleep set-up ...), then keeps whatever
// is changed afterwards. Bump it only when every unit should take new defaults.
#define GEN5_DEFAULTS_REV 1

// ---- The built-in Expert map ----------------------------------------------
// Lock % by throttle (rows) and road speed (columns), interpolated in between:
//   - 60 % throttle and over: full lock (100 %) up to 100 mph, then a straight
//     taper to 50 % at 180 mph (and 50 % above that)
//   - under 60 % throttle: straight line from 0 % lock at a closed throttle up to
//     that full-throttle value, so light throttle and car parks get little lock
// lock = (throttle / 60, at most 1) x (100 % to 100 mph, down to 50 % at 180 mph)
// The speed axis is in km/h (what the firmware uses): 20, 40, 60, 80, 100, 180 mph.
#define GEN5_SPEED_AXIS_KMH {0, 32, 64, 97, 129, 161, 290}
#define GEN5_THROTTLE_AXIS_PCT {0, 10, 20, 30, 40, 50, 60}
#define GEN5_LOCK_MAP                          \
  {                                            \
    {0, 0, 0, 0, 0, 0, 0},         /*  0 % */  \
    {17, 17, 17, 17, 17, 17, 8},   /* 10 % */  \
    {33, 33, 33, 33, 33, 33, 17},  /* 20 % */  \
    {50, 50, 50, 50, 50, 50, 25},  /* 30 % */  \
    {67, 67, 67, 67, 67, 67, 33},  /* 40 % */  \
    {83, 83, 83, 83, 83, 83, 42},  /* 50 % */  \
    {100, 100, 100, 100, 100, 100, 50} /* 60 % and over */ \
  }
