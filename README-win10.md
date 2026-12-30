# Proton 9 ARM64EC — Windows 10 shell, revision 2

This cumulative change targets [teldommm/wine at 692bd49](https://github.com/teldommm/wine/tree/692bd49bdeeb68de59e5a724909b8761c1240959). Apply it once to the original tree. The first revision is already included.

The Explorer shell, visual style and frame changes were adapted from [The412Banner/proton-wine v21](https://github.com/The412Banner/proton-wine/tree/463f533671ea5070e507103ac25a8ae7530c2a1d), including the Android desktop, icon selection, Explorer theme and win32u frame patches. See COPYING.LIB for the Wine license.

## Build

Use the project's existing build-proton9.yml workflow. Regenerate configure using autogen.sh and rerun configuration before compiling. Include win10.msstyles when packaging. Install Explorer, win32u and uxtheme together.

## Use

Right-click an empty area of the Wine virtual desktop and select **Display Properties**. Choose **Windows 10** or **Windows Classic** under **Style**, then click **Apply**. The Windows 10 Start menu also has a Settings button.

The default style is Windows 10. Follow system uses the brightness of the Wine window background. Light mode and Dark mode override it for the shell, title bars and themed controls. Applications that draw their own interface can keep their own colors. The shell uses Segoe UI when available and falls back to Tahoma.

Choose a taskbar button size independently of the row count. Compact mode with one row shows only the time. The desktop background option draws over the existing wallpaper without replacing its file. A custom wallpaper is retained by default. Preferences are stored per Wine prefix. No environment variables are required.

## Device checks

Test both a fresh prefix and an existing prefix. Open a program from Start, change the color mode and accent, then test the caption buttons. Toggle the clock and background, change the button size and switch to Windows Classic. Restart the container and switch back through Display Properties. Verify foreground switching, minimizing and restoring a game on the target device.
