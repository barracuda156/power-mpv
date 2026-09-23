/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <libavutil/common.h>
#include <AvailabilityMacros.h>

#include "input/keycodes.h"

#include "osdep/mac/events_objc.h"
#include "osdep/mac/compat_legacy.h"
#include "video/out/cocoa_common.h"

#include "window.h"

// Manual (pre-Lion) fullscreen hides the menubar/dock. On 10.6+ this is done
// with -[NSApplication setPresentationOptions:]; on 10.5, which lacks it, with
// Carbon's SetSystemUIMode(). (api-floor §3)
#if MAC_OS_X_VERSION_MIN_REQUIRED < 1060
#include <Carbon/Carbon.h>
#endif

static void mpv_set_menubar_hidden(BOOL hidden)
{
#if MAC_OS_X_VERSION_MIN_REQUIRED >= 1060
    [NSApp setPresentationOptions:hidden ?
        (NSApplicationPresentationAutoHideMenuBar |
         NSApplicationPresentationAutoHideDock) :
        NSApplicationPresentationDefault];
#else
    if (hidden)
        SetSystemUIMode(kUIModeAllHidden, kUIOptionAutoShowMenuBar);
    else
        SetSystemUIMode(kUIModeNormal, 0);
#endif
}

@interface MpvVideoWindow()
@property(nonatomic, retain) NSScreen *targetScreen;
@property(nonatomic, retain) NSScreen *previousScreen;
@property(nonatomic, retain) NSScreen *currentScreen;
@property(nonatomic, retain) NSScreen *unfScreen;

- (NSRect)frameRect:(NSRect)frameRect forCenteredContentSize:(NSSize)newSize;
- (void)setCenteredContentSize:(NSSize)newSize;
- (void)setStyleMask:(NSWindowStyleMask)style;
- (void)setCoversScreen:(BOOL)flag;
- (void)setLegacyFullScreen:(BOOL)willBeFullscreen onScreen:(NSScreen *)target;
- (void)dismissLegacyFullScreenWindow;
@end

// -[NSWindow setStyleMask:] is 10.6+. Before that a window's style mask is
// fixed at creation and the selector does not exist at all, so calling it
// raises NSInvalidArgumentException. Probe NSWindow itself rather than self:
// this class overrides the selector, so -respondsToSelector: on an instance
// would always answer YES. (api-floor §1)
static BOOL mpv_can_set_style_mask(void)
{
#if MAC_OS_X_VERSION_MIN_REQUIRED >= 1060
    // The deployment target already guarantees the setter exists; 10.6+ builds
    // keep the original code path with no runtime check and never compile in
    // any different behavior.
    return YES;
#else
    static int cached = -1;
    if (cached < 0)
        cached = [NSWindow instancesRespondToSelector:@selector(setStyleMask:)];
    return cached != 0;
#endif
}

@implementation MpvVideoWindow

@synthesize adapter = _adapter;
@synthesize targetScreen = _target_screen;
@synthesize previousScreen = _previous_screen;
@synthesize currentScreen = _current_screen;
@synthesize unfScreen = _unf_screen;

- (id)initWithContentRect:(NSRect)content_rect
                styleMask:(NSWindowStyleMask)style_mask
                  backing:(NSBackingStoreType)buffering_type
                    defer:(BOOL)flag
                   screen:(NSScreen *)screen
{
    if (self = [super initWithContentRect:content_rect
                                styleMask:style_mask
                                  backing:buffering_type
                                    defer:flag
                                   screen:screen]) {
        [self setBackgroundColor:[NSColor whiteColor]];
        [self setMinSize:NSMakeSize(50,50)];
        // NSWindowCollectionBehaviorFullScreenPrimary is 10.7 (Lion native
        // fullscreen); there is no equivalent pre-10.7, so it is omitted.

        [self setTargetScreen:screen];
        [self setCurrentScreen:screen];
        [self setUnfScreen:screen];
        _is_animating = 0;
        // convertRectToScreen: is 10.7+; use the 10.0-safe point-based
        // convertBaseToScreen: (scale is always 1.0, so size is unchanged).
        _unfs_content_frame = [[self contentView] frame];
        _unfs_content_frame.origin =
            [self convertBaseToScreen:_unfs_content_frame.origin];
    }
    return self;
}

- (void)setStyleMask:(NSWindowStyleMask)style
{
    // Pre-10.6 the mask is immutable; do nothing instead of raising. The
    // fullscreen path uses -setLegacyFullScreen:onScreen: there, and a runtime
    // border toggle (--border) is simply not expressible — the mask chosen in
    // create_window() at startup is final.
    if (!mpv_can_set_style_mask())
        return;

    NSResponder *nR = [self firstResponder];
    [super setStyleMask:style];
    [self makeFirstResponder:nR];
}

// The entire Lion native-fullscreen path was removed (api-floor §1):
// -toggleFullScreen: (10.7), the NSWindowStyleMaskFullScreen style bit (10.7),
// the NSWindowDelegate Lion fullscreen protocol, and
// -windowDidChangeBackingProperties: (10.7). Fullscreen is reimplemented below
// as classic manual/borderless fullscreen, which is the only thing available
// pre-10.7. -setFullScreen: is driven directly from vo_cocoa_fullscreen().

- (void)setFullScreen:(BOOL)willBeFullscreen
{
    if (willBeFullscreen == _in_fullscreen)
        return;

    NSScreen *target = [[self adapter] getTargetScreen];
    if (!target)
        target = [self screen];
    if (!target)
        target = [NSScreen mainScreen];

    if (!mpv_can_set_style_mask()) {
        [self setLegacyFullScreen:willBeFullscreen onScreen:target];
        return;
    }

    if (willBeFullscreen) {
        // Save windowed state for restore.
        _fs_saved_frame      = [self frame];
        _fs_saved_style_mask = [self styleMask];
        _fs_saved_level      = [self level];

        // Set the fullscreen flag *before* -setFrame: so -constrainFrameRect:
        // lets the full-screen (menubar-covering) frame through unclamped.
        _in_fullscreen = YES;

        // Borderless window covering the whole screen, with the menubar/dock
        // auto-hidden. Deliberately do NOT raise the window level above
        // NSMainMenuWindowLevel: the auto-hide reveal slides the menubar in
        // UNDER any window sitting above its level, which made the menubar
        // unreachable in fullscreen (and system status extras composited
        // over a black strip). At normal level, AutoHideMenuBar/AutoShow
        // handles the mouse-to-top reveal correctly.
        [self setStyleMask:NSWindowStyleMaskBorderless];
        [self setFrame:[target frame] display:YES];
        mpv_set_menubar_hidden(YES);
        [self makeKeyAndOrderFront:nil];

        [[self adapter] windowDidEnterFullScreen];
    } else {
        _in_fullscreen = NO;

        mpv_set_menubar_hidden(NO);
        [self setStyleMask:_fs_saved_style_mask];
        [self setLevel:_fs_saved_level];
        [self setFrame:_fs_saved_frame display:YES];
        [self makeKeyAndOrderFront:nil];

        [[self adapter] windowDidExitFullScreen];
    }
}

// --- 10.5 fallback -------------------------------------------------------
// A window's style mask is immutable before 10.6, so -setFullScreen: cannot
// turn this window borderless in place. Instead a second, borderless window is
// created to cover the screen and the view hierarchy — and with it the
// NSOpenGLContext's drawable — is moved into it, then moved back on the way
// out. 10.6+ never reaches any of this: mpv_can_set_style_mask() is
// a compile-time YES there.

- (void)setCoversScreen:(BOOL)flag
{
    // Only used so -constrainFrameRect:toScreen: lets the screen-covering
    // (menubar-overlapping) frame through unclamped on the fullscreen window.
    _in_fullscreen = flag;
}

- (void)dismissLegacyFullScreenWindow
{
    if (!_fs_window)
        return;

    mpv_set_menubar_hidden(NO);
    // Callers must have put this window back on screen first: -setView:
    // on an NSOpenGLContext whose view sits in an off-screen window leaves
    // the context without a drawable. The teardown caller (-close) is
    // the exception, and does not care -- nothing draws again.
    [[self adapter] moveContentViewToWindow:self];

    [_fs_window setDelegate:nil];
    [_fs_window close];
    [_fs_window release];
    _fs_window = nil;
}

- (void)setLegacyFullScreen:(BOOL)willBeFullscreen onScreen:(NSScreen *)target
{
    if (willBeFullscreen) {
        // Save windowed state for restore. The style mask is not saved: it
        // never changes on this path.
        _fs_saved_frame = [self frame];
        _fs_saved_level = [self level];
        _in_fullscreen  = YES;

        _fs_window = [[MpvVideoWindow alloc]
                         initWithContentRect:[target frame]
                                   styleMask:NSWindowStyleMaskBorderless
                                     backing:NSBackingStoreBuffered
                                       defer:NO
                                      screen:target];
        // Own it explicitly rather than relying on -close releasing it.
        [_fs_window setReleasedWhenClosed:NO];
        [_fs_window setCoversScreen:YES];
        [_fs_window setAdapter:[self adapter]];
        [_fs_window setDelegate:_fs_window];
        [_fs_window setBackgroundColor:[NSColor blackColor]];
        // Inherit the windowed level (raised only by --ontop): as on 10.6,
        // a window above NSMainMenuWindowLevel makes the auto-hide menubar
        // reveal slide in underneath it, i.e. unreachable.
        [_fs_window setLevel:[self level]];
        // -constrainFrameRect: is bypassed by -setCoversScreen: above, so this
        // pins the exact screen frame no matter what AppKit did during init.
        [_fs_window setFrame:[target frame] display:NO];

        mpv_set_menubar_hidden(YES);
        [_fs_window makeKeyAndOrderFront:nil];
        [[self adapter] moveContentViewToWindow:_fs_window];
        [self orderOut:nil];
        [_fs_window makeMainWindow];

        [[self adapter] windowDidEnterFullScreen];
    } else {
        _in_fullscreen = NO;

        // Show the windowed window (with the menubar back, so
        // -constrainFrameRect: sees the real visible frame) *before* moving
        // the views back into it, so the GL context reattaches to an on-screen
        // surface.
        mpv_set_menubar_hidden(NO);
        [self setLevel:_fs_saved_level];
        [self setFrame:_fs_saved_frame display:NO];
        [self makeKeyAndOrderFront:nil];
        [self makeMainWindow];

        [self dismissLegacyFullScreenWindow];

        [[self adapter] windowDidExitFullScreen];
    }
}

- (void)close
{
    // Tearing down while still in fullscreen must not leave the borderless
    // window — and a hidden menubar/dock — behind. _fs_window is always nil on
    // 10.6+, where this is a plain [super close].
    if (_fs_window) {
        _in_fullscreen = NO;
        [self dismissLegacyFullScreenWindow];
    }
    [super close];
}

- (void)windowDidChangeScreen:(NSNotification *)notification
{
    [[self adapter] windowDidChangeScreen:notification];

    if (!_is_animating && ![[self currentScreen] isEqual:[self screen]]) {
        [self setPreviousScreen:[self screen]];
    }
    if (![[self currentScreen] isEqual:[self screen]]) {
        [[self adapter] windowDidChangePhysicalScreen];
    }

    [self setCurrentScreen:[self screen]];
}

- (void)windowDidChangeScreenProfile:(NSNotification *)notification
{
    [[self adapter] didChangeWindowedScreenProfile:notification];
}

- (void)windowDidResignKey:(NSNotification *)notification
{
    [[self adapter] windowDidResignKey:notification];
}

- (void)windowDidBecomeKey:(NSNotification *)notification
{
    [[self adapter] windowDidBecomeKey:notification];
}

- (void)windowWillMove:(NSNotification *)notification
{
    [[self adapter] windowWillMove:notification];
}

- (BOOL)canBecomeMainWindow { return YES; }
- (BOOL)canBecomeKeyWindow { return YES; }

- (BOOL)windowShouldClose:(id)sender
{
    cocoa_put_key(MP_KEY_CLOSE_WIN);
    // We have to wait for MPlayer to handle this,
    // otherwise we are in trouble if the
    // MP_KEY_CLOSE_WIN handler is disabled
    return NO;
}

- (void)normalSize { [self mulSize:1.0f]; }

- (void)halfSize { [self mulSize:0.5f];}

- (void)doubleSize { [self mulSize:2.0f];}

- (void)mulSize:(float)multiplier
{
    char cmd[50];
    snprintf(cmd, sizeof(cmd), "set window-scale %f", multiplier);
    [[self adapter] putCommand:cmd];
}

- (void)updateBorder:(int)border
{
    int borderStyle = NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|
                 NSWindowStyleMaskMiniaturizable;
    if (border) {
        int window_mask = [self styleMask] & ~NSWindowStyleMaskBorderless;
        window_mask |= borderStyle;
        [self setStyleMask:window_mask];
    } else {
        int window_mask = [self styleMask] & ~borderStyle;
        window_mask |= NSWindowStyleMaskBorderless;
        [self setStyleMask:window_mask];
    }

    if (![[self adapter] isInFullScreenMode]) {
        // XXX: workaround to force redrawing of window decoration
        if (border) {
            NSRect frame = [self frame];
            frame.size.width += 1;
            [self setFrame:frame display:YES];
            frame.size.width -= 1;
            [self setFrame:frame display:YES];
        }

        [self setContentAspectRatio:_unfs_content_frame.size];
    }
}

- (NSRect)frameRect:(NSRect)f forCenteredContentSize:(NSSize)ns
{
    NSRect cr  = [self contentRectForFrameRect:f];
    CGFloat dx = (cr.size.width  - ns.width)  / 2;
    CGFloat dy = (cr.size.height - ns.height) / 2;
    return NSInsetRect(f, dx, dy);
}

- (void)setCenteredContentSize:(NSSize)ns
{
    NSRect f  = [self frameRect:[self frame] forCenteredContentSize:ns];
    NSRect vf = [([self screen] ?: [NSScreen mainScreen]) visibleFrame];

    if (NSMaxX(f) > NSMaxX(vf))
        f.origin.x = NSMaxX(vf) - NSWidth(f);
    if (NSMinX(f) < NSMinX(vf))
        f.origin.x = NSMinX(vf);
    if (NSMinY(f) < NSMinY(vf))
        f.origin.y = NSMinY(vf);
    if (NSMaxY(f) > NSMaxY(vf))
        f.origin.y = NSMaxY(vf) - NSHeight(f);

    [self setFrame:f display:NO animate:NO];
}

- (NSRect)calculateWindowPositionForScreen:(NSScreen *)screen withoutBounds:(BOOL)withoutBounds
{
    NSRect frame = [self frameRectForContentRect:_unfs_content_frame];
    NSRect targetFrame = [screen frame];
    NSRect targetVisibleFrame = [screen visibleFrame];
    NSRect unfsScreenFrame = [[self unfScreen] frame];
    NSRect visibleWindow = NSIntersectionRect(unfsScreenFrame, frame);

    // calculate visible area of every side
    CGFloat left = frame.origin.x - unfsScreenFrame.origin.x;
    CGFloat right = unfsScreenFrame.size.width -
        (frame.origin.x - unfsScreenFrame.origin.x + frame.size.width);
    CGFloat bottom = frame.origin.y - unfsScreenFrame.origin.y;
    CGFloat top = unfsScreenFrame.size.height -
        (frame.origin.y - unfsScreenFrame.origin.y + frame.size.height);

    // normalize visible areas, decide which one to take horizontal/vertical
    CGFloat x_per = (unfsScreenFrame.size.width - visibleWindow.size.width);
    CGFloat y_per = (unfsScreenFrame.size.height - visibleWindow.size.height);
    if (x_per != 0) x_per = (left >= 0 || right < 0 ? left : right)/x_per;
    if (y_per != 0) y_per = (bottom >= 0 || top < 0 ? bottom : top)/y_per;

    // calculate visible area for every side for target screen
    CGFloat x_new_left = targetFrame.origin.x +
        (targetFrame.size.width - visibleWindow.size.width)*x_per;
    CGFloat x_new_right = targetFrame.origin.x + targetFrame.size.width -
        (targetFrame.size.width - visibleWindow.size.width)*x_per - frame.size.width;
    CGFloat y_new_bottom = targetFrame.origin.y +
        (targetFrame.size.height - visibleWindow.size.height)*y_per;
    CGFloat y_new_top = targetFrame.origin.y + targetFrame.size.height -
        (targetFrame.size.height - visibleWindow.size.height)*y_per - frame.size.height;

    // calculate new coordinates, decide which one to take horizontal/vertical
    frame.origin.x = left >= 0 || right < 0 ? x_new_left : x_new_right;
    frame.origin.y = bottom >= 0 || top < 0 ? y_new_bottom : y_new_top;

    // don't place new window on top of a visible menubar
    CGFloat top_mar = targetFrame.size.height -
        (frame.origin.y - targetFrame.origin.y + frame.size.height);
    CGFloat menuBarHeight = targetFrame.size.height -
        (targetVisibleFrame.size.height + targetVisibleFrame.origin.y);

    if (top_mar < menuBarHeight)
        frame.origin.y -= top-menuBarHeight;

    if (withoutBounds)
        return frame;

    //screen bounds right and left
    if (frame.origin.x + frame.size.width > targetFrame.origin.x + targetFrame.size.width)
        frame.origin.x = targetFrame.origin.x + targetFrame.size.width - frame.size.width;
    if (frame.origin.x < targetFrame.origin.x)
        frame.origin.x = targetFrame.origin.x;

    //screen bounds top and bottom
    if (frame.origin.y + frame.size.height > targetFrame.origin.y + targetFrame.size.height)
        frame.origin.y = targetFrame.origin.y + targetFrame.size.height - frame.size.height;
    if (frame.origin.y < targetFrame.origin.y)
        frame.origin.y = targetFrame.origin.y;

    return frame;
}

- (NSRect)constrainFrameRect:(NSRect)nf toScreen:(NSScreen *)screen
{
    // In manual fullscreen the frame must cover the whole screen (including
    // the menubar area), so never clamp it to the visible frame.
    if (_in_fullscreen)
        return nf;

    if ((_is_animating && ![[self adapter] isInFullScreenMode]) ||
        (!_is_animating && [[self adapter] isInFullScreenMode]))
    {
        return nf;
    }

    screen = screen ?: [self screen] ?: [NSScreen mainScreen];
    NSRect of  = [self frame];
    NSRect vf  = [_is_animating ? [self targetScreen] : screen visibleFrame];
    NSRect ncf = [self contentRectForFrameRect:nf];

    // Prevent the window's titlebar from exiting the screen on the top edge.
    // This introduces a 'snap to top' behaviour.
    if (NSMaxY(nf) > NSMaxY(vf))
        nf.origin.y = NSMaxY(vf) - NSHeight(nf);

    // Prevent the window's titlebar from exiting the screen on the bottom edge.
    if (NSMaxY(ncf) < NSMinY(vf))
        nf.origin.y = NSMinY(vf) + NSMinY(ncf) - NSMaxY(ncf);

    // Prevent window from exiting the screen on the right edge
    if (NSMinX(nf) > NSMaxX(vf))
        nf.origin.x = NSMaxX(vf) - NSWidth(nf);

    // Prevent window from exiting the screen on the left
    if (NSMaxX(nf) < NSMinX(vf))
        nf.origin.x = NSMinX(vf);

    if (NSHeight(nf) < NSHeight(vf) && NSHeight(of) > NSHeight(vf) &&
        ![[self adapter] isInFullScreenMode])
        // If the window height is smaller than the visible frame, but it was
        // bigger previously recenter the smaller window vertically. This is
        // needed to counter the 'snap to top' behaviour.
        nf.origin.y = (NSHeight(vf) - NSHeight(nf)) / 2;

    return nf;
}

- (void)windowWillStartLiveResize:(NSNotification *)notification
{
    [[self adapter] windowWillStartLiveResize:notification];
}

- (void)windowDidEndLiveResize:(NSNotification *)notification
{
    [[self adapter] windowDidEndLiveResize:notification];
    [self setFrame:[self constrainFrameRect:[self frame] toScreen:[self screen]]
           display:NO];
}

- (void)tryDequeueSize
{
    if (_queued_video_size.width <= 0.0 || _queued_video_size.height <= 0.0)
        return;

    [self setContentAspectRatio:_queued_video_size];
    [self setCenteredContentSize:_queued_video_size];
    _queued_video_size = NSZeroSize;
}

- (void)queueNewVideoSize:(NSSize)newSize
{
    _unfs_content_frame = [self frameRect:_unfs_content_frame forCenteredContentSize:newSize];
    if (![[self adapter] isInFullScreenMode]) {
        if (NSEqualSizes(_queued_video_size, newSize))
            return;
        _queued_video_size = newSize;
        [self tryDequeueSize];
    }
}

- (void)windowDidBecomeMain:(NSNotification *)notification
{
    [self tryDequeueSize];
}
@end
