#ifndef RC_PROFILE_H
#define RC_PROFILE_H

#define PROFILE_EXE "ICC2007.exe"
#define PROFILE_GUEST_ROOT "C:\\BrianLara2007"
#define PROFILE_GUEST_EXE "ICC2007.exe"
#define PROFILE_TITLE "Brian Lara International Cricket 2007"

/* Add install and hardware settings once verified against a working build. */
#define BRIAN_REGISTRY "Software\\Codemasters\\International Cricket 2007"
#define PROFILE_REGISTRY \
    { BRIAN_REGISTRY, "IGADisabled", 4, NULL, 1 }, \
    { BRIAN_REGISTRY, "Display Width", 4, NULL, 640 }, \
    { BRIAN_REGISTRY, "Display Height", 4, NULL, 480 }, \
    { BRIAN_REGISTRY, "Refresh Rate", 4, NULL, 60 }, \
    { BRIAN_REGISTRY, "Display Format", 4, NULL, 22 }, \
    { BRIAN_REGISTRY, "Fullscreen", 4, NULL, 0 }, \
    { BRIAN_REGISTRY, "MultiSample", 4, NULL, 0 }, \
    { BRIAN_REGISTRY, "Audio Mode", 4, NULL, 0 },

#endif
