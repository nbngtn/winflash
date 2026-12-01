#ifndef _ISS_H
#define _ISS_H

#include <stdbool.h>
#include <CoreFoundation/CoreFoundation.h>
#include <ApplicationServices/ApplicationServices.h>
#include <sys/types.h>

/** @brief Initialize resources
 * @return true on success, false on failure
 */
bool iss_init(void);

/** @brief Clean up resources */
void iss_destroy(void);

/** @brief The direction to switch spaces towards */
typedef enum {
    ISSDirectionLeft = 0,
    ISSDirectionRight = 1
} ISSDirection;

/**
 * @brief Describes the current space state for the active display.
 */
typedef struct {
    unsigned int currentIndex; /**< Zero-based index of the active space */
    unsigned int spaceCount;   /**< Total number of user-visible spaces */
    char displayID[128];       /**< UUID string of the display */
} ISSSpaceInfo;

/**
 * @brief Performs the space switch if the requested move is within bounds.
 * @param direction The direction to switch spaces towards
 * @return true if the switch was posted, false if blocked by bounds or errors
 */
bool iss_switch(ISSDirection direction);

/**
 * @brief Retrieves the current space info for the display where the cursor is located.
 * @param info Output pointer that receives the info struct.
 * @return true on success, false if unavailable (e.g. API failure)
 */
bool iss_get_space_info(ISSSpaceInfo *info);

/**
 * @brief Retrieves the current space info for the active menu-bar display.
 * @param info Output pointer that receives the info struct.
 * @return true on success, false if unavailable (e.g. API failure)
 */
bool iss_get_menubar_space_info(ISSSpaceInfo *info);

/**
 * @brief Determines if a move in the given direction is allowed for the info.
 * @param info Space info snapshot.
 * @param direction Desired direction to move.
 * @return true if the move is permissible.
 */
bool iss_can_move(ISSSpaceInfo info, ISSDirection direction);

/**
 * @brief Attempts to switch directly to the provided space index.
 * @param targetIndex Zero-based index for the desired space.
 * @return true if the request succeeded (already on target or switches posted)
 */
bool iss_switch_to_index(unsigned int targetIndex);

/**
 * @brief Enables or disables interception of trackpad horizontal swipe gestures.
 *
 * When enabled, native horizontal dock-swipe gestures are suppressed and
 * replaced with instant space switches (no sliding animation).
 * @param enabled true to intercept, false to pass gestures through normally.
 */
void iss_set_swipe_override(bool enabled);

/**
 * @brief Callback invoked after any successful space switch.
 * @param newSpaceIndex Zero-based index of the space that was switched to.
 */
typedef void (*ISSSwitchCallback)(unsigned int newSpaceIndex);

/**
 * @brief Registers a callback invoked after each successful space switch.
 * @param callback Function pointer, or NULL to clear.
 */
void iss_set_switch_callback(ISSSwitchCallback callback);

/**
 * @brief Resets the predicted space indices so the next bounds check falls back
 * to live CGS data. Call this whenever the active space changes externally
 * (e.g. from activeSpaceDidChangeNotification).
 */
void iss_reset_predictions(void);

// MARK: - Public API

/**
 * @brief Returns true when App Exposé is currently active.
 * Detects a Dock layer-18 overlay combined with 1-2 layer-20 windows.
 */
bool iss_is_expose_active(void);

/**
 * @brief Returns true when Mission Control is currently active.
 * Detects a Dock layer-18 overlay combined with 3+ layer-20 windows.
 */
bool iss_is_mission_control_active(void);

/**
 * @brief Enables or disables experimental overlay detection.
 * When disabled, iss_is_expose_active() and iss_is_mission_control_active() always return false.
 * @param enabled true to enable detection, false to disable.
 */
void iss_set_overlay_detection_enabled(bool enabled);

/**
 * @brief Sets the gesture speed for swipe override
 * @param speed The velocity value for the gesture
 */
void iss_set_gesture_speed(double speed);

/** @brief Outcome of iss_switch_to_app_space(). */
typedef enum {
    ISSAppSpaceNoWindow = 0,       /**< The app has no window on any Space we can reach */
    ISSAppSpaceAlreadyVisible = 1, /**< A window of the app is already on a visible Space */
    ISSAppSpaceSwitched = 2,       /**< Instant switch gestures were posted */
    ISSAppSpaceFailed = 3          /**< Lookup or switching failed */
} ISSAppSpaceResult;

/**
 * @brief Instantly switches to the Space holding the given app's most recently used window.
 *
 * Intended to be called when an app is activated (Cmd-Tab, Dock, Spotlight...)
 * while macOS's own "switch to a Space with open windows for the application"
 * behavior is turned off. Works per display: when the window lives on a
 * different display than the cursor, the cursor is moved onto that window so
 * the switch applies to the right display.
 * @param pid Process ID of the activated application.
 */
ISSAppSpaceResult iss_switch_to_app_space(pid_t pid);

/** @brief Events from the built-in window switcher's key handling. */
typedef enum {
    ISSSwitcherEventNext = 0,     /**< Modifier+Tab or Right arrow */
    ISSSwitcherEventPrevious = 1, /**< Modifier+Shift+Tab or Left arrow */
    ISSSwitcherEventCommit = 2,   /**< Modifier released or Return */
    ISSSwitcherEventCancel = 3    /**< Escape */
} ISSSwitcherEvent;

/** @brief Modifier that, held with Tab, opens the built-in window switcher. */
typedef enum {
    ISSSwitcherModifierCommand = 0, /**< Cmd-Tab; the macOS app switcher is turned off while enabled */
    ISSSwitcherModifierOption = 1   /**< Option-Tab */
} ISSSwitcherModifier;

typedef void (*ISSWindowSwitcherCallback)(ISSSwitcherEvent event);

/**
 * @brief Enables the built-in window switcher's key handling in the event tap.
 * The callback runs synchronously on the main thread. With the Command
 * modifier, the system Cmd-Tab is disabled until this is turned off or
 * iss_destroy() runs.
 */
void iss_set_window_switcher(bool enabled, ISSSwitcherModifier modifier,
                             ISSWindowSwitcherCallback callback);

/**
 * @brief Callback invoked when the Cmd-Tab app switcher commits (Cmd released
 * after Cmd+Tab). Called synchronously from the event tap on the main thread,
 * while the switcher is still on screen and before the Dock activates the app.
 */
typedef void (*ISSAppSwitcherCommitCallback)(void);

/**
 * @brief Registers the Cmd-Tab commit callback, or NULL to stop tracking.
 */
void iss_set_app_switcher_commit_callback(ISSAppSwitcherCommitCallback callback);

/**
 * @brief Instantly switches to the Space holding a specific window.
 * Used when a window switcher (e.g. a per-window Cmd-Tab replacement) focuses
 * a window on another Space. Same display handling as iss_switch_to_app_space().
 * @param windowID The CGWindowID of the window.
 */
ISSAppSpaceResult iss_switch_to_window_space(uint32_t windowID);

/**
 * @brief Number of Spaces a window belongs to (0 for minimized/hidden windows).
 */
unsigned int iss_window_space_count(uint32_t windowID);

/**
 * @brief Returns the CGWindowID behind an Accessibility window element, or 0.
 */
uint32_t iss_window_id_for_ax_element(AXUIElementRef element);

/**
 * @brief Returns true while instant-switch gestures posted by ISS are still settling.
 */
bool iss_is_switch_in_flight(void);

/**
 * @brief Looks up a Space ID inside a CGSCopyManagedDisplaySpaces() result.
 * @param displays Array of display dictionaries.
 * @param spaceID The Space to look for.
 * @param outInfo Receives the display ID, Space count and current index of the display holding the Space.
 * @param outIndex Receives the zero-based index of the Space on that display.
 * @return true if the Space was found.
 */
bool iss_find_space_in_display_list(CFArrayRef displays, uint64_t spaceID,
                                    ISSSpaceInfo *outInfo, unsigned int *outIndex);

#endif /* _ISS_H */
