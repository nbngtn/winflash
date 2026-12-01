#include "include/ISS.h"
#include "event_serialize.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGEventTypes.h>
#include <assert.h>
#include <dlfcn.h>
#include <float.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static const CGEventField kCGSEventTypeField = (CGEventField)55;
static const CGEventField kCGEventGestureHIDType = (CGEventField)110;
static const CGEventField kCGEventGestureSwipeMotion = (CGEventField)123;
static const CGEventField kCGEventGestureSwipeProgress = (CGEventField)124;
static const CGEventField kCGEventGestureSwipePositionX = (CGEventField)125;
static const CGEventField kCGEventGestureSwipeVelocityX = (CGEventField)129;
static const CGEventField kCGEventGestureSwipeVelocityY = (CGEventField)130;
static const CGEventField kCGEventGesturePhase = (CGEventField)132;
static const CGEventField kCGEventGesturePhaseAlias = (CGEventField)134;
static const CGEventField kCGEventGestureZoomDeltaY = (CGEventField)138;
static const CGEventField kCGEventSourceUnixProcessIDAlias = (CGEventField)169;

// See IOHIDEventType enum in IOHIDFamily
static const uint32_t kIOHIDEventTypeDockSwipe = 23;

typedef uint32_t CGSEventType;
enum {
    kCGSEventScrollWheel = 22,
    kCGSEventZoom = 28,
    kCGSEventGesture = 29,
    kCGSEventDockControl = 30,
    kCGSEventFluidTouchGesture = 31,
};

typedef CF_ENUM(uint8_t, CGSGesturePhase) {
    kCGSGesturePhaseNone = 0,
    kCGSGesturePhaseBegan = 1,
    kCGSGesturePhaseChanged = 2,
    kCGSGesturePhaseEnded = 4,
    kCGSGesturePhaseCancelled = 8,
    kCGSGesturePhaseMayBegin = 128,
};

// Limited subset of motion constants observed in synthetic Dock swipe traces.
typedef CF_ENUM(uint16_t, CGGestureMotion) {
    kCGGestureMotionHorizontal = 1,
};

typedef int32_t CGSConnectionID;
typedef uint64_t CGSSpaceID;

extern CFArrayRef CGSCopyManagedDisplaySpaces(CGSConnectionID connection, CFStringRef display) __attribute__((weak_import));
extern CFStringRef CGSCopyActiveMenuBarDisplayIdentifier(CGSConnectionID connection) __attribute__((weak_import));
extern CGSConnectionID CGSMainConnectionID(void) __attribute__((weak_import));
extern CGSSpaceID CGSGetActiveSpace(CGSConnectionID connection) __attribute__((weak_import));
// Mask 0x7 asks for every Space a window belongs to (current, others, all).
extern AXError _AXUIElementGetWindow(AXUIElementRef element, CGWindowID *outWindowID) __attribute__((weak_import));
extern CFArrayRef CGSCopySpacesForWindows(CGSConnectionID connection, int mask, CFArrayRef windowIDs) __attribute__((weak_import));

static CFMachPortRef globalTap = NULL;
static CFRunLoopSourceRef globalSource = NULL;

// Overlay detection state
static bool overlayDetectionEnabled = false;

// Swipe override state
static bool swipeOverrideEnabled = false;
static bool swipeTracking = false;
static bool swipeFired = false;

// Our macOS 27 swipes re-enter the tap with sourcePid == 0, so count them out instead
static unsigned int syntheticEventsToPassThrough = 0;

// Gesture speed state
static double gestureSpeed = 2000.0;

static ISSSwitchCallback switchCallback = NULL;

// Built-in window switcher (Windows-style Alt-Tab)
static ISSWindowSwitcherCallback windowSwitcherCallback = NULL;
static CGEventFlags windowSwitcherModifier = 0;
static bool windowSwitcherOpen = false;
static const int64_t kKeyCodeReturn = 36;
static const int64_t kKeyCodeLeftArrow = 123;
static const int64_t kKeyCodeRightArrow = 124;
static const CGEventFlags kSwitcherModifierMask =
    kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate | kCGEventFlagMaskControl;

// Private: toggles system symbolic hotkeys (1 = Cmd-Tab, 2 = Cmd-Shift-Tab).
extern CGError CGSSetSymbolicHotKeyEnabled(int hotKey, bool enabled) __attribute__((weak_import));
static bool nativeCommandTabDisabled = false;
static void set_native_command_tab_enabled(bool enabled);

// Cmd-Tab app switcher tracking
static ISSAppSwitcherCommitCallback appSwitcherCommitCallback = NULL;
static bool appSwitcherActive = false;
static const int64_t kKeyCodeTab = 48;
static const int64_t kKeyCodeEscape = 53;

// Predictions dictionary: DisplayID (CFStringRef) -> Index (CFNumberRef)
static CFMutableDictionaryRef predictionsDict = NULL;

// While our own gestures are still being animated, CGS reports an
// intermediate space and the Dock fires space-change notifications for each
// hop. Trusting either during a burst makes us overshoot past the last space,
// which on macOS 27 wedges the Dock (black screen) until it times out. Keep
// predictions authoritative until the Dock has been quiet for this long.
static const CFTimeInterval kPredictionTTL = 1.0;
static CFAbsoluteTime lastGestureTime = 0;

static bool gestures_in_flight(void) {
    return CFAbsoluteTimeGetCurrent() - lastGestureTime < kPredictionTTL;
}

static bool get_prediction(const char *displayID, unsigned int *outIndex) {
    if (!displayID || !predictionsDict) {
        return false;
    }
    if (!gestures_in_flight()) {
        CFDictionaryRemoveAllValues(predictionsDict);
        return false;
    }
    
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    const void *value = CFDictionaryGetValue(predictionsDict, key);
    CFRelease(key);

    if (value) {
        CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, outIndex);
        return true;
    }
    return false;
}

static void set_prediction(const char *displayID, unsigned int index) {
    if (!displayID || !predictionsDict) {
        return;
    }
    
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    CFNumberRef val = CFNumberCreate(NULL, kCFNumberIntType, &index);
    CFDictionarySetValue(predictionsDict, key, val);
    CFRelease(key);
    CFRelease(val);
}

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo);
static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay);
static bool iss_perform_switch_gesture(ISSDirection direction, double velocity);
static bool iss_switch_with_info(const ISSSpaceInfo *info, ISSDirection direction);
static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction);

static ISSDirection iss_direction_from_gesture_value(double value) {
    // Map the intercepted gesture value to the app's logical direction.
    return value > 0.0 ? ISSDirectionRight : ISSDirectionLeft;
}

// Perform a swipe-override switch: get space info, compute target, switch,
// and notify the handler with the target index.
static void swipe_override_switch(ISSDirection dir) {
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        iss_perform_switch_gesture(dir, gestureSpeed);
        return;
    }

    unsigned int predicted;
    unsigned int current = get_prediction(info.displayID, &predicted) ? predicted : info.currentIndex;
    unsigned int target = dir == ISSDirectionLeft ? current - 1 : current + 1;

    if (iss_switch_with_info(&info, dir)) {
        set_prediction(info.displayID, target);
        if (switchCallback) { switchCallback(target); }
    }
}

static CGEventRef eventTapCallback(CGEventTapProxy proxy, CGEventType type,
                                   CGEventRef event, void *refcon) {
    (void)proxy;
    (void)refcon;

    // Re-enable if the system disabled our tap for being too slow
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (globalTap) CGEventTapEnable(globalTap, true);
        // Anything we posted while disabled never reaches us, so stop waiting for it
        syntheticEventsToPassThrough = 0;
        // We may have missed the modifier release; close the switcher.
        if (windowSwitcherOpen && windowSwitcherCallback) {
            windowSwitcherOpen = false;
            windowSwitcherCallback(ISSSwitcherEventCancel);
        }
        return event;
    }

    CGSEventType eventType =
        (CGSEventType)CGEventGetIntegerValueField(event, kCGSEventTypeField);

    // Our own events come back within milliseconds; a count left over after the
    // burst would let real trackpad swipes slip past the override
    if (syntheticEventsToPassThrough > 0 && !gestures_in_flight()) {
        syntheticEventsToPassThrough = 0;
    }

    if (syntheticEventsToPassThrough > 0 &&
        (eventType == kCGSEventDockControl || eventType == kCGSEventGesture)) {
        syntheticEventsToPassThrough--;
        return event;
    }

    // Built-in window switcher: Modifier+Tab opens it / moves the selection,
    // releasing the modifier commits. Keys it uses are swallowed.
    if (windowSwitcherCallback &&
        (type == kCGEventKeyDown || type == kCGEventKeyUp || type == kCGEventFlagsChanged)) {
        CGEventFlags flags = CGEventGetFlags(event);
        bool modifierDown = (flags & windowSwitcherModifier) != 0;
        if (type == kCGEventFlagsChanged) {
            if (windowSwitcherOpen && !modifierDown) {
                windowSwitcherOpen = false;
                windowSwitcherCallback(ISSSwitcherEventCommit);
            }
        } else {
            int64_t keyCode = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
            bool shift = (flags & kCGEventFlagMaskShift) != 0;
            // Only the chosen modifier (plus Shift) may be held to open it.
            bool onlyOurModifier = (flags & kSwitcherModifierMask) == windowSwitcherModifier;
            if (keyCode == kKeyCodeTab && modifierDown && (windowSwitcherOpen || onlyOurModifier)) {
                if (type == kCGEventKeyDown) {
                    windowSwitcherOpen = true;
                    windowSwitcherCallback(shift ? ISSSwitcherEventPrevious : ISSSwitcherEventNext);
                }
                return NULL;
            }
            if (windowSwitcherOpen) {
                if (type == kCGEventKeyDown) {
                    if (keyCode == kKeyCodeEscape) {
                        windowSwitcherOpen = false;
                        windowSwitcherCallback(ISSSwitcherEventCancel);
                    } else if (keyCode == kKeyCodeLeftArrow) {
                        windowSwitcherCallback(ISSSwitcherEventPrevious);
                    } else if (keyCode == kKeyCodeRightArrow) {
                        windowSwitcherCallback(ISSSwitcherEventNext);
                    } else if (keyCode == kKeyCodeReturn) {
                        windowSwitcherOpen = false;
                        windowSwitcherCallback(ISSSwitcherEventCommit);
                    }
                }
                // Nothing typed while the switcher is open reaches the app.
                return NULL;
            }
        }
    }

    // Follow the Cmd-Tab switcher: Cmd+Tab opens it, releasing Cmd commits the
    // selection. Report the commit while the switcher is still on screen, before
    // the Dock activates the app, so the Space can change without waiting.
    if (appSwitcherCommitCallback &&
        (type == kCGEventKeyDown || type == kCGEventFlagsChanged)) {
        CGEventFlags flags = CGEventGetFlags(event);
        bool commandDown = (flags & kCGEventFlagMaskCommand) != 0;
        if (type == kCGEventKeyDown) {
            int64_t keyCode = CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode);
            if (commandDown && keyCode == kKeyCodeTab) {
                appSwitcherActive = true;
            } else if (keyCode == kKeyCodeEscape) {
                appSwitcherActive = false;
            }
        } else if (appSwitcherActive && !commandDown) {
            appSwitcherActive = false;
            appSwitcherCommitCallback();
        }
    }

    if (!swipeOverrideEnabled) return event;

    // Pass through synthetic events (non-HID source). Real gesture events
    // from the trackpad have sourcePid == 0 (HID kernel).
    if (eventType == kCGSEventDockControl || eventType == kCGSEventGesture) {
        pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID);
        if (sourcePid != 0) return event;
    }

    if (eventType == kCGSEventDockControl) {
        uint32_t hidType =
            (uint32_t)CGEventGetIntegerValueField(event, kCGEventGestureHIDType);
        if (hidType != kIOHIDEventTypeDockSwipe) return event;

        uint16_t motion =
            (uint16_t)CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion);
        if (motion != kCGGestureMotionHorizontal) return event;

        CGSGesturePhase phase =
            (CGSGesturePhase)CGEventGetIntegerValueField(event, kCGEventGesturePhase);

        switch (phase) {
        case kCGSGesturePhaseBegan:
            if (iss_is_expose_active()) return event;
            swipeTracking = true;
            swipeFired = false;
            return NULL;

        case kCGSGesturePhaseChanged: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double progress =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
                if (progress != 0.0) {
                    ISSDirection dir = iss_direction_from_gesture_value(progress);
                    swipeFired = true;
                    swipe_override_switch(dir);
                }
            }
            return NULL;
        }

        case kCGSGesturePhaseEnded: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double velocity =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeVelocityX);
                if (velocity != 0.0) {
                    ISSDirection dir = iss_direction_from_gesture_value(velocity);
                    swipeFired = true;
                    swipe_override_switch(dir);
                }
            }
            swipeTracking = false;
            swipeFired = false;
            if (iss_requires_event_augmentation()) {
                // On macOS 27 the Dock needs the real ended event to close its gesture
                // state; zero the motion so it doesn't switch a second time
                CGEventSetDoubleValueField(event, kCGEventGestureSwipeProgress, 0.0);
                CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityX, 0.0);
                CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityY, 0.0);
                return event;
            }
            return NULL;
        }

        case kCGSGesturePhaseCancelled:
            swipeTracking = false;
            swipeFired = false;
            return NULL;

        default:
            return swipeTracking ? NULL : event;
        }
    }

    // Suppress companion gesture events during active swipe tracking
    if (eventType == kCGSEventGesture && swipeTracking) {
        return NULL;
    }

    return event;
}

static bool cgs_symbols_available(void) {
    return (&CGSMainConnectionID != NULL) &&
           (&CGSGetActiveSpace != NULL) &&
           (&CGSCopyManagedDisplaySpaces != NULL);
}

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo) {
    if (!displayDict || !outInfo) {
        return false;
    }

    memset(outInfo->displayID, 0, sizeof(outInfo->displayID));
    CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
    if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID()) {
        CFStringGetCString(identifier, outInfo->displayID, sizeof(outInfo->displayID), kCFStringEncodingUTF8);
    }

    const void *spacesValue = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
    if (!spacesValue || CFGetTypeID(spacesValue) != CFArrayGetTypeID()) {
        return false;
    }

    // Try to get current space from display dict (more accurate per-display)
    CGSSpaceID displayActiveSpace = 0;
    const void *currentSpaceValue = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
    if (currentSpaceValue && CFGetTypeID(currentSpaceValue) == CFDictionaryGetTypeID()) {
        CFDictionaryRef currentSpaceDict = (CFDictionaryRef)currentSpaceValue;
        CFNumberRef currentSpaceID = (CFNumberRef)CFDictionaryGetValue(currentSpaceDict, CFSTR("id64"));
        if (currentSpaceID && CFGetTypeID(currentSpaceID) == CFNumberGetTypeID()) {
            CFNumberGetValue(currentSpaceID, kCFNumberSInt64Type, &displayActiveSpace);
        }
    }
    
    // Use display-specific active space if available, otherwise use global
    CGSSpaceID targetActiveSpace = displayActiveSpace != 0 ? displayActiveSpace : activeSpace;
    bool hasTargetActiveSpace = displayActiveSpace != 0 || hasActiveSpace;

    CFArrayRef spaces = (CFArrayRef)spacesValue;
    const CFIndex spaceCount = CFArrayGetCount(spaces);

    unsigned int totalSpaces = 0;
    unsigned int activeIndex = 0;
    bool foundActive = false;

    for (CFIndex i = 0; i < spaceCount; i++) {
        const void *spaceValue = CFArrayGetValueAtIndex(spaces, i);
        if (!spaceValue || CFGetTypeID(spaceValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef spaceDict = (CFDictionaryRef)spaceValue;
        CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
        if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) {
            continue;
        }

        CGSSpaceID candidate = 0;
        if (CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
            if (!foundActive && hasTargetActiveSpace && candidate == targetActiveSpace) {
                activeIndex = totalSpaces;
                foundActive = true;
            }
            totalSpaces++;
        }
    }

    if (totalSpaces == 0 || (hasTargetActiveSpace && !foundActive)) {
        return false;
    }

    outInfo->spaceCount = totalSpaces;
    outInfo->currentIndex = foundActive ? activeIndex : 0;
    return true;
}

static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay) {
    if (!cgs_symbols_available()) {
        fprintf(stderr, "ISS: required CGS symbols missing\n");
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        fprintf(stderr, "ISS: CGSMainConnectionID returned 0\n");
        return false;
    }

    CGSSpaceID activeSpace = 0;
    bool hasActiveSpace = false;
    if (&CGSGetActiveSpace != NULL) {
        activeSpace = CGSGetActiveSpace(connection);
        if (activeSpace != 0) {
            hasActiveSpace = true;
        } else {
            fprintf(stderr, "ISS: CGSGetActiveSpace returned 0\n");
            return false;
        }
    }

    // Get display identifier based on mode
    CFStringRef activeDisplayIdentifier = NULL;
    
    if (useCursorDisplay) {
        // Get display where cursor is located
        CGEventRef tempEvent = CGEventCreate(NULL);
        if (tempEvent) {
            CGPoint cursorLocation = CGEventGetLocation(tempEvent);
            CFRelease(tempEvent);

            CGDirectDisplayID cursorDisplay = 0;
            uint32_t cursorDisplayCount = 0;

            if (CGGetDisplaysWithPoint(cursorLocation, 1, &cursorDisplay, &cursorDisplayCount) == kCGErrorSuccess && cursorDisplayCount > 0) {
                CFUUIDRef displayUUID = CGDisplayCreateUUIDFromDisplayID(cursorDisplay);
                if (displayUUID) {
                    activeDisplayIdentifier = CFUUIDCreateString(NULL, displayUUID);
                    CFRelease(displayUUID);
                }
            }
        }
    } else {
        // Get menubar display
        if (&CGSCopyActiveMenuBarDisplayIdentifier != NULL) {
            activeDisplayIdentifier = CGSCopyActiveMenuBarDisplayIdentifier(connection);
        }
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, activeDisplayIdentifier);
    if (!displays && activeDisplayIdentifier) {
        displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    }
    if (!displays) {
        if (activeDisplayIdentifier) {
            CFRelease(activeDisplayIdentifier);
        }
        return false;
    }

    const CFIndex displayCount = CFArrayGetCount(displays);
    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;

    for (CFIndex i = 0; i < displayCount; i++) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, i);
        if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef displayDict = (CFDictionaryRef)displayValue;

        if (!fallbackDisplay) {
            fallbackDisplay = displayDict;
        }

        if (!activeDisplayIdentifier || targetDisplay) {
            continue;
        }

        CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
        if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID() && CFEqual(identifier, activeDisplayIdentifier)) {
            targetDisplay = displayDict;
        }
    }

    if (!targetDisplay) {
        targetDisplay = fallbackDisplay;
    }

    bool success = false;
    if (targetDisplay) {
        success = extract_space_info_from_display(targetDisplay, activeSpace, hasActiveSpace, info);
    }

    if (activeDisplayIdentifier) {
        CFRelease(activeDisplayIdentifier);
    }
    CFRelease(displays);

    return success;
}

static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction) {
    if (!info) {
        return false;
    }
    if (info->spaceCount == 0) {
        return true;
    }

    unsigned int predicted;
    unsigned int current = get_prediction(info->displayID, &predicted) ? predicted : info->currentIndex;

    if (direction == ISSDirectionLeft) {
        return current == 0;
    }

    return current + 1 >= info->spaceCount;
}

bool iss_can_move(ISSSpaceInfo info, ISSDirection direction) {
    return !iss_should_block_switch(&info, direction);
}

/** @brief Minimal signed swipe progress for every gesture phase.
 *
 * A small nonzero value minimizes visible travel while retaining direction;
 * velocity still commits the gesture.
 */
double iss_swipe_progress_for_phase(CGSGesturePhase phase, ISSDirection direction) {
    (void)phase;
    const bool isRight = (direction == ISSDirectionRight);
    const double magnitude = 0.000016;
    return isRight ? magnitude : -magnitude;
}

// The fling on the ended phase is what commits the switch on macOS 27. The payload
// field is 16.16 fixed point (max ~32767), so the speed setting isn't reused here.
static const double kModernFlingVelocity = 9999.0;

// Cached natural scrolling preference; -1 means re-read it
static int naturalScrolling = -1;

// Posted by System Settings when the natural scrolling checkbox is toggled
static void natural_scrolling_changed(CFNotificationCenterRef center, void *observer,
                                      CFNotificationName name, const void *object,
                                      CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)name;
    (void)object;
    (void)userInfo;
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication);
    naturalScrolling = -1;
}

// On macOS 27 right is negative, and the Dock reads the posted sign through the
// natural scrolling preference, so it flips again with natural scrolling off.
static double iss_modern_swipe_sign(ISSDirection direction) {
    if (naturalScrolling < 0) {
        Boolean valid = false;
        Boolean natural = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"),
                                                          kCFPreferencesAnyApplication, &valid);
        naturalScrolling = (!valid || natural) ? 1 : 0;
    }
    const double sign = (direction == ISSDirectionRight) ? -1.0 : 1.0;
    return naturalScrolling ? sign : -sign;
}

static bool iss_post_modern_dock_swipe(CGSGesturePhase phase, ISSDirection direction) {
    const double sign = iss_modern_swipe_sign(direction);

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    // Near-zero progress (the smallest non-zero 16.16 value) leaves nothing to animate.
    // Full progress switches too, but the previous space flashes before it lands.
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, sign * 0.000016);
    // Fields a real trackpad swipe carries (from FasterSwiper's traces).
    CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
    CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias, (double)mach_absolute_time());
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);
    // Match FasterSwiper: only the Ended event carries velocity.
    if (phase == kCGSGesturePhaseEnded) {
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, sign * kModernFlingVelocity);
    }

    CGEventRef augmented = iss_augment_dock_swipe_event(ev);
    CFRelease(ev);
    if (!augmented) {
        return false;
    }

    // The Dock ignores a DockControl event without a companion gesture event
    CGEventRef companion = CGEventCreate(NULL);
    if (!companion) {
        CFRelease(augmented);
        return false;
    }
    CGEventSetIntegerValueField(companion, kCGSEventTypeField, kCGSEventGesture);

    if (globalTap) {
        syntheticEventsToPassThrough += 2;
    }
    CGEventPost(kCGSessionEventTap, augmented);
    CGEventPost(kCGSessionEventTap, companion);
    CFRelease(augmented);
    CFRelease(companion);
    return true;
}

static bool iss_post_dock_swipe(CGSGesturePhase phase, ISSDirection direction, double velocity) {
    if (iss_requires_event_augmentation()) {
        return iss_post_modern_dock_swipe(phase, direction);
    }

    const bool isRight = (direction == ISSDirectionRight);
    const double progress = iss_swipe_progress_for_phase(phase, direction);

    // Velocity of gesture based on speed setting
    const double vel = isRight ? velocity : -velocity;

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, progress);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, vel);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityY, vel);
    CGEventPost(kCGSessionEventTap, ev);
    CFRelease(ev);
    return true;
}

static bool iss_perform_switch_gesture(ISSDirection direction, double velocity) {
    // Send three gesture events--began, changed, and ended
    // If we only send two then mission control doesn't work.
    lastGestureTime = CFAbsoluteTimeGetCurrent();
    return iss_post_dock_swipe(kCGSGesturePhaseBegan,   direction, velocity)
        && iss_post_dock_swipe(kCGSGesturePhaseChanged, direction, velocity)
        && iss_post_dock_swipe(kCGSGesturePhaseEnded,   direction, velocity);
}

/** @brief Walks a CGWindowListCopyWindowInfo result
 *
 * Used for trying to determine if Exposé or Mission Control is active.
 *
 * @param windowList The window list to scan
 * @param outLayer18Count The count of layer-18 windows
 * @param outLayer20Count The count of layer-20 windows
 */
static void scan_dock_window_list(CFArrayRef windowList,
                                  int *outLayer18Count,
                                  int *outLayer20Count) {
    *outLayer18Count = 0;
    *outLayer20Count = 0;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(info, CFSTR("kCGWindowOwnerName"));
        if (!owner || !CFEqual(owner, CFSTR("Dock"))) continue;
        int layer = 0;
        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(info, CFSTR("kCGWindowLayer"));
        if (layerNum) {
            CFNumberGetValue(layerNum, kCFNumberIntType, &layer);
        }
        if (layer == 18) {
            (*outLayer18Count)++;
            continue;
        }
        if (layer == 20) {
            (*outLayer20Count)++;
        }
    }
}

// Testable helpers
bool iss_is_expose_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // App Exposé: layer-18 present, at least one layer-20, AND count(layer=20) <= count(layer=18)
    return layer18Count > 0 && layer20Count > 0 && layer20Count <= layer18Count;
}

bool iss_is_mission_control_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // Mission Control: layer-18 present AND count(layer=20) > count(layer=18)
    return layer18Count > 0 && layer20Count > layer18Count;
}

/// Returns true when App Exposé is active (1-2 layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_expose_active(void) {
    if (!overlayDetectionEnabled) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_expose_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

/// Returns true when Mission Control is active (3+ layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_mission_control_active(void) {
    if (!overlayDetectionEnabled) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = iss_is_mission_control_detected_in_window_list(windowList);
    CFRelease(windowList);
    return result;
}

void iss_set_overlay_detection_enabled(bool enabled) {
    overlayDetectionEnabled = enabled;
}

bool iss_init(void) {
    if (globalTap) {
        return true;
    }

    if (!predictionsDict) {
        predictionsDict = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp)
        | CGEventMaskBit(kCGEventFlagsChanged)
        | (1ULL << kCGSEventGesture) | (1ULL << kCGSEventDockControl);
    globalTap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionDefault,
        mask,
        eventTapCallback,
        NULL
    );

    if (!globalTap) {
        return false;
    }

    globalSource = CFMachPortCreateRunLoopSource(NULL, globalTap, 0);
    if (!globalSource) {
        CFRelease(globalTap);
        globalTap = NULL;
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
    CGEventTapEnable(globalTap, true);

    naturalScrolling = -1;
    CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(),
                                    &naturalScrolling, natural_scrolling_changed,
                                    CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                    NULL, CFNotificationSuspensionBehaviorDeliverImmediately);

    return true;
}

void iss_destroy(void) {
    syntheticEventsToPassThrough = 0;
    windowSwitcherCallback = NULL;
    if (nativeCommandTabDisabled) {
        set_native_command_tab_enabled(true);
    }
    if (predictionsDict) {
        CFRelease(predictionsDict);
        predictionsDict = NULL;
    }
    if (globalTap) {
        CFNotificationCenterRemoveObserver(CFNotificationCenterGetDistributedCenter(),
                                           &naturalScrolling,
                                           CFSTR("SwipeScrollDirectionDidChangeNotification"),
                                           NULL);
        CGEventTapEnable(globalTap, false);
        if (globalSource) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
            CFRelease(globalSource);
            globalSource = NULL;
        }
        CFRelease(globalTap);
        globalTap = NULL;
    }
}

bool iss_get_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, true);
}

bool iss_get_menubar_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, false);
}

static bool iss_switch_with_info(const ISSSpaceInfo *info, ISSDirection direction) {
    if (iss_should_block_switch(info, direction)) {
        return false;
    }
    if (!iss_perform_switch_gesture(direction, gestureSpeed)) {
        return false;
    }

    return true;
}

bool iss_switch(ISSDirection direction) {
    ISSSpaceInfo info;
    if (iss_get_space_info(&info)) {
        unsigned int predicted;
        unsigned int current = get_prediction(info.displayID, &predicted) ? predicted : info.currentIndex;
        unsigned int target = direction == ISSDirectionLeft ? current - 1 : current + 1;

        if (!iss_switch_with_info(&info, direction)) {
            return false;
        }
        set_prediction(info.displayID, target);
        if (switchCallback) { switchCallback(target); }
        return true;
    }

    return iss_perform_switch_gesture(direction, gestureSpeed);
}

// Posts the gestures that move the given display from its current Space to targetIndex.
static bool switch_display_to_index(const ISSSpaceInfo *info, unsigned int targetIndex) {
    assert(info->spaceCount > 0);

    bool outOfBounds = targetIndex >= info->spaceCount;
    if (outOfBounds) {
        targetIndex = info->spaceCount - 1;
    }

    unsigned int predicted;
    unsigned int currentIndex = get_prediction(info->displayID, &predicted) ? predicted : info->currentIndex;

    if (currentIndex == targetIndex) {
        return !outOfBounds;
    }

    ISSDirection direction = currentIndex < targetIndex ? ISSDirectionRight : ISSDirectionLeft;
    unsigned int steps = direction == ISSDirectionRight ? (targetIndex - currentIndex) : (currentIndex - targetIndex);

    // Multiply velocity by number of steps for faster multi-space switching
    double velocity = gestureSpeed * steps;

    for (unsigned int i = 0; i < steps; i++) {
        if (!iss_perform_switch_gesture(direction, velocity)) {
            return false;
        }
    }

    set_prediction(info->displayID, targetIndex);
    if (switchCallback) { switchCallback(targetIndex); }
    return !outOfBounds;
}

bool iss_switch_to_index(unsigned int targetIndex) {
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        return false;
    }

    return switch_display_to_index(&info, targetIndex);
}

bool iss_is_switch_in_flight(void) {
    return gestures_in_flight();
}

// MARK: - Switch to the Space of an activated app

bool iss_find_space_in_display_list(CFArrayRef displays, uint64_t spaceID,
                                    ISSSpaceInfo *outInfo, unsigned int *outIndex) {
    if (!displays || !outInfo || !outIndex || spaceID == 0) {
        return false;
    }

    const CFIndex displayCount = CFArrayGetCount(displays);
    for (CFIndex d = 0; d < displayCount; d++) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, d);
        if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) {
            continue;
        }
        CFDictionaryRef displayDict = (CFDictionaryRef)displayValue;

        const void *spacesValue = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
        if (!spacesValue || CFGetTypeID(spacesValue) != CFArrayGetTypeID()) {
            continue;
        }

        // Index Spaces the same way extract_space_info_from_display() does,
        // so the result can be fed straight into switch_display_to_index().
        CFArrayRef spaces = (CFArrayRef)spacesValue;
        const CFIndex spaceCount = CFArrayGetCount(spaces);
        unsigned int counted = 0;
        bool found = false;
        unsigned int foundIndex = 0;
        for (CFIndex i = 0; i < spaceCount; i++) {
            const void *spaceValue = CFArrayGetValueAtIndex(spaces, i);
            if (!spaceValue || CFGetTypeID(spaceValue) != CFDictionaryGetTypeID()) {
                continue;
            }
            CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue((CFDictionaryRef)spaceValue, CFSTR("id64"));
            if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) {
                continue;
            }
            uint64_t candidate = 0;
            if (!CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
                continue;
            }
            if (!found && candidate == spaceID) {
                found = true;
                foundIndex = counted;
            }
            counted++;
        }

        if (!found) {
            continue;
        }

        // The display's own current Space gives us its current index.
        ISSSpaceInfo info;
        memset(&info, 0, sizeof(info));
        if (!extract_space_info_from_display(displayDict, 0, false, &info)) {
            return false;
        }
        *outInfo = info;
        *outIndex = foundIndex;
        return true;
    }

    return false;
}

static bool window_is_regular(CFDictionaryRef windowInfo) {
    int layer = -1;
    CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(windowInfo, kCGWindowLayer);
    if (!layerNum || !CFNumberGetValue(layerNum, kCFNumberIntType, &layer) || layer != 0) {
        return false;
    }
    double alpha = 1.0;
    CFNumberRef alphaNum = (CFNumberRef)CFDictionaryGetValue(windowInfo, kCGWindowAlpha);
    if (alphaNum && CFNumberGetValue(alphaNum, kCFNumberDoubleType, &alpha) && alpha <= 0.0) {
        return false;
    }
    CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(windowInfo, kCGWindowBounds);
    CGRect bounds;
    if (!boundsDict || !CGRectMakeWithDictionaryRepresentation(boundsDict, &bounds)) {
        return false;
    }
    // Skip tiny helper windows (status items, invisible key windows, ...)
    return bounds.size.width > 40 && bounds.size.height > 40;
}

static pid_t window_owner_pid(CFDictionaryRef windowInfo) {
    pid_t ownerPid = 0;
    CFNumberRef pidNum = (CFNumberRef)CFDictionaryGetValue(windowInfo, kCGWindowOwnerPID);
    if (pidNum) {
        CFNumberGetValue(pidNum, kCFNumberIntType, &ownerPid);
    }
    return ownerPid;
}

static CGWindowID window_number(CFDictionaryRef windowInfo) {
    CGWindowID windowID = 0;
    CFNumberRef idNum = (CFNumberRef)CFDictionaryGetValue(windowInfo, kCGWindowNumber);
    if (idNum) {
        CFNumberGetValue(idNum, kCFNumberSInt32Type, &windowID);
    }
    return windowID;
}

static void append_window_id(CFMutableArrayRef ids, CGWindowID windowID) {
    if (windowID == 0) {
        return;
    }
    int64_t value = windowID;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
    if (!number) {
        return;
    }
    CFArrayAppendValue(ids, number);
    CFRelease(number);
}

// One pass over the window server's list (no Accessibility round-trips to the
// app being activated, which can stall while it is busy activating).
// Windows come back front to back, so the app's most recently used window is
// first. Returns NULL and sets *outVisible when a window is already on screen.
static CFArrayRef copy_candidate_windows(pid_t pid, bool *outVisible) {
    *outVisible = false;
    CFArrayRef windows = CGWindowListCopyWindowInfo(
        kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!windows) {
        return NULL;
    }

    CFMutableArrayRef ids = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    const CFIndex count = CFArrayGetCount(windows);
    for (CFIndex i = 0; ids && i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windows, i);
        if (window_owner_pid(info) != pid || !window_is_regular(info)) {
            continue;
        }
        CFBooleanRef onscreen = (CFBooleanRef)CFDictionaryGetValue(info, kCGWindowIsOnscreen);
        if (onscreen && CFBooleanGetValue(onscreen)) {
            *outVisible = true;
            break;
        }
        append_window_id(ids, window_number(info));
    }
    CFRelease(windows);

    if (*outVisible && ids) {
        CFRelease(ids);
        return NULL;
    }
    return ids;
}

static bool copy_window_bounds(CGWindowID windowID, CGRect *outBounds) {
    int64_t value = windowID;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
    if (!number) {
        return false;
    }
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFRelease(number);
    if (!ids) {
        return false;
    }
    CFArrayRef described = CGWindowListCreateDescriptionFromArray(ids);
    CFRelease(ids);
    if (!described) {
        return false;
    }
    bool ok = false;
    if (CFArrayGetCount(described) > 0) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(described, 0);
        CFDictionaryRef boundsDict = (CFDictionaryRef)CFDictionaryGetValue(info, kCGWindowBounds);
        ok = boundsDict && CGRectMakeWithDictionaryRepresentation(boundsDict, outBounds);
    }
    CFRelease(described);
    return ok;
}

// Finds the active display whose UUID string matches displayID.
static bool display_for_uuid_string(const char *displayID, CGDirectDisplayID *outDisplay) {
    CGDirectDisplayID displays[32];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(32, displays, &count) != kCGErrorSuccess) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(displays[i]);
        if (!uuid) {
            continue;
        }
        CFStringRef uuidString = CFUUIDCreateString(NULL, uuid);
        CFRelease(uuid);
        if (!uuidString) {
            continue;
        }
        char buffer[128];
        bool match = CFStringGetCString(uuidString, buffer, sizeof(buffer), kCFStringEncodingUTF8)
            && strcasecmp(buffer, displayID) == 0;
        CFRelease(uuidString);
        if (match) {
            *outDisplay = displays[i];
            return true;
        }
    }
    return false;
}

// Space gestures act on the display under the cursor. When the target Space
// belongs to another display, move the cursor onto the target window (or the
// middle of that display) first. Does nothing when Spaces span all displays.
static void move_cursor_to_display_if_needed(const char *displayID, CGWindowID windowID) {
    CGDirectDisplayID targetDisplay = 0;
    if (!display_for_uuid_string(displayID, &targetDisplay)) {
        return;
    }

    CGEventRef tempEvent = CGEventCreate(NULL);
    if (!tempEvent) {
        return;
    }
    CGPoint cursor = CGEventGetLocation(tempEvent);
    CFRelease(tempEvent);

    CGRect displayBounds = CGDisplayBounds(targetDisplay);
    if (CGRectContainsPoint(displayBounds, cursor)) {
        return;
    }

    CGPoint target = CGPointMake(CGRectGetMidX(displayBounds), CGRectGetMidY(displayBounds));
    CGRect windowBounds;
    if (copy_window_bounds(windowID, &windowBounds)) {
        CGPoint windowCenter = CGPointMake(CGRectGetMidX(windowBounds), CGRectGetMidY(windowBounds));
        if (CGRectContainsPoint(displayBounds, windowCenter)) {
            target = windowCenter;
        }
    }

    CGWarpMouseCursorPosition(target);
    // Re-associate right away so the warp doesn't freeze the mouse for a moment.
    CGAssociateMouseAndMouseCursorPosition(true);
}

// Switches to the Space of the first candidate window that sits on exactly one
// known Space. Candidates are CFNumbers of CGWindowIDs, in priority order.
static ISSAppSpaceResult switch_to_first_window_space(CGSConnectionID connection, CFArrayRef candidates) {
    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    if (!displays) {
        return ISSAppSpaceFailed;
    }

    ISSAppSpaceResult result = ISSAppSpaceNoWindow;
    const CFIndex candidateCount = CFArrayGetCount(candidates);
    for (CFIndex i = 0; i < candidateCount; i++) {
        CFNumberRef windowNumber = (CFNumberRef)CFArrayGetValueAtIndex(candidates, i);
        CFArrayRef single = CFArrayCreate(NULL, (const void **)&windowNumber, 1, &kCFTypeArrayCallBacks);
        if (!single) {
            continue;
        }
        CFArrayRef spaces = CGSCopySpacesForWindows(connection, 0x7, single);
        CFRelease(single);
        if (!spaces) {
            continue;
        }

        // Minimized windows belong to no Space; sticky windows to several.
        // Only a window on exactly one known Space is a clear target.
        ISSSpaceInfo info;
        unsigned int targetIndex = 0;
        bool found = false;
        if (CFArrayGetCount(spaces) == 1) {
            CFNumberRef spaceNumber = (CFNumberRef)CFArrayGetValueAtIndex(spaces, 0);
            uint64_t spaceID = 0;
            if (spaceNumber && CFGetTypeID(spaceNumber) == CFNumberGetTypeID()
                && CFNumberGetValue(spaceNumber, kCFNumberSInt64Type, &spaceID)) {
                found = iss_find_space_in_display_list(displays, spaceID, &info, &targetIndex);
            }
        }
        CFRelease(spaces);
        if (!found) {
            continue;
        }

        if (info.currentIndex == targetIndex) {
            result = ISSAppSpaceAlreadyVisible;
            break;
        }

        int64_t windowID = 0;
        CFNumberGetValue(windowNumber, kCFNumberSInt64Type, &windowID);
        move_cursor_to_display_if_needed(info.displayID, (CGWindowID)windowID);

        result = switch_display_to_index(&info, targetIndex) ? ISSAppSpaceSwitched : ISSAppSpaceFailed;
        break;
    }

    CFRelease(displays);
    return result;
}

ISSAppSpaceResult iss_switch_to_app_space(pid_t pid) {
    if (pid <= 0 || !cgs_symbols_available() || &CGSCopySpacesForWindows == NULL) {
        return ISSAppSpaceFailed;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return ISSAppSpaceFailed;
    }

    bool visible = false;
    CFArrayRef candidates = copy_candidate_windows(pid, &visible);
    if (visible) {
        return ISSAppSpaceAlreadyVisible;
    }
    if (!candidates) {
        return ISSAppSpaceFailed;
    }

    ISSAppSpaceResult result = switch_to_first_window_space(connection, candidates);
    CFRelease(candidates);
    return result;
}

ISSAppSpaceResult iss_switch_to_window_space(uint32_t windowID) {
    if (windowID == 0 || !cgs_symbols_available() || &CGSCopySpacesForWindows == NULL) {
        return ISSAppSpaceFailed;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return ISSAppSpaceFailed;
    }

    CFMutableArrayRef candidates = CFArrayCreateMutable(NULL, 1, &kCFTypeArrayCallBacks);
    if (!candidates) {
        return ISSAppSpaceFailed;
    }
    append_window_id(candidates, (CGWindowID)windowID);
    ISSAppSpaceResult result = switch_to_first_window_space(connection, candidates);
    CFRelease(candidates);
    return result;
}

unsigned int iss_window_space_count(uint32_t windowID) {
    if (windowID == 0 || !cgs_symbols_available() || &CGSCopySpacesForWindows == NULL) {
        return 0;
    }
    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return 0;
    }
    int64_t value = windowID;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
    if (!number) {
        return 0;
    }
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)&number, 1, &kCFTypeArrayCallBacks);
    CFRelease(number);
    if (!ids) {
        return 0;
    }
    CFArrayRef spaces = CGSCopySpacesForWindows(connection, 0x7, ids);
    CFRelease(ids);
    if (!spaces) {
        return 0;
    }
    unsigned int count = (unsigned int)CFArrayGetCount(spaces);
    CFRelease(spaces);
    return count;
}

uint32_t iss_window_id_for_ax_element(AXUIElementRef element) {
    if (!element || &_AXUIElementGetWindow == NULL) {
        return 0;
    }
    CGWindowID windowID = 0;
    if (_AXUIElementGetWindow(element, &windowID) != kAXErrorSuccess) {
        return 0;
    }
    return windowID;
}

void iss_set_swipe_override(bool enabled) {
    swipeOverrideEnabled = enabled;
    if (!enabled) {
        swipeTracking = false;
        swipeFired = false;
    }
}

void iss_set_gesture_speed(double speed) {
    gestureSpeed = speed;
}

void iss_reset_predictions(void) {
    // Space-change notifications fire for every intermediate hop of our own
    // gestures; ignore them until the burst has settled.
    if (gestures_in_flight()) return;
    if (predictionsDict) {
        CFDictionaryRemoveAllValues(predictionsDict);
    }
}

static void set_native_command_tab_enabled(bool enabled) {
    if (&CGSSetSymbolicHotKeyEnabled == NULL) {
        return;
    }
    CGSSetSymbolicHotKeyEnabled(1, enabled);
    CGSSetSymbolicHotKeyEnabled(2, enabled);
    nativeCommandTabDisabled = !enabled;
}

void iss_set_window_switcher(bool enabled, ISSSwitcherModifier modifier,
                             ISSWindowSwitcherCallback callback) {
    windowSwitcherOpen = false;
    windowSwitcherCallback = (enabled && callback) ? callback : NULL;
    windowSwitcherModifier = modifier == ISSSwitcherModifierOption
        ? kCGEventFlagMaskAlternate : kCGEventFlagMaskCommand;

    // Using Cmd-Tab means taking it over from the macOS app switcher.
    // The first call also repairs a Cmd-Tab left disabled by a crash.
    static bool nativeStateSynced = false;
    bool wantNativeOff = windowSwitcherCallback && modifier == ISSSwitcherModifierCommand;
    if (!nativeStateSynced || wantNativeOff != nativeCommandTabDisabled) {
        nativeStateSynced = true;
        set_native_command_tab_enabled(!wantNativeOff);
    }
}

void iss_set_app_switcher_commit_callback(ISSAppSwitcherCommitCallback callback) {
    appSwitcherCommitCallback = callback;
    appSwitcherActive = false;
}

void iss_set_switch_callback(ISSSwitchCallback callback) {
    switchCallback = callback;
}
