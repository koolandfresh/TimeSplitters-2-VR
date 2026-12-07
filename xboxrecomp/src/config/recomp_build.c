/*
 * recomp_build.c - what this build is: its name, its version, the commit it
 * was built from and when.
 *
 * Whoever builds a release says so in a header of five strings,
 * recomp_build_stamp.h, in <build>/generated (tools/android/build_apk.py
 * writes it before every build, from its --build-name (else its --label),
 * --build-by, --version-name, --build-commit and --build-date):
 *
 *     #define RECOMP_BUILD_NAME    "TimeSplitters 2 VR"
 *     #define RECOMP_BUILD_BY      "koolandfresh"
 *     #define RECOMP_BUILD_VERSION "0.1.0"
 *     #define RECOMP_BUILD_COMMIT  "44460a0"
 *     #define RECOMP_BUILD_DATE    "6 Dec 2026 00:41"
 *
 * A build with no such header (a developer's, from the command line) has
 * empty strings, and says so where it is asked (the VR menu's About page).
 * Only this file reads the header, so a new stamp compiles one file.
 */
#include "recomp_config.h"

#if defined(__has_include)
#  if __has_include("recomp_build_stamp.h")
#    include "recomp_build_stamp.h"
#  endif
#endif

#ifndef RECOMP_BUILD_NAME
#define RECOMP_BUILD_NAME ""
#endif
#ifndef RECOMP_BUILD_BY
#define RECOMP_BUILD_BY ""
#endif
#ifndef RECOMP_BUILD_VERSION
#define RECOMP_BUILD_VERSION ""
#endif
#ifndef RECOMP_BUILD_COMMIT
#define RECOMP_BUILD_COMMIT ""
#endif
#ifndef RECOMP_BUILD_DATE
#define RECOMP_BUILD_DATE ""
#endif

const char *recomp_build_name(void)    { return RECOMP_BUILD_NAME; }
const char *recomp_build_by(void)      { return RECOMP_BUILD_BY; }
const char *recomp_build_version(void) { return RECOMP_BUILD_VERSION; }
const char *recomp_build_commit(void)  { return RECOMP_BUILD_COMMIT; }
const char *recomp_build_date(void)    { return RECOMP_BUILD_DATE; }
