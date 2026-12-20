// lnome-settings: the options table, loading/saving, and the niri config generator.
#include "settings.h"
#include "../lnome-common/theme.h"

#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

// Rows leave the trailing fields they don't use (choices) out.
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
// clang-format off
static const Option OPTIONS[] = {
	// group, key, type, default, min, max, step, label, subtitle, unit, section, depends
	{"windows", "focus-ring", OPT_BOOL, "true", 0, 0, 0, "Focus ring",
	 "Coloured outline around the focused window", NULL, "Focus ring", NULL},
	{"windows", "focus-ring-width", OPT_INT, "4", 1, 16, 1, "Width", NULL, "px", "Focus ring", "windows.focus-ring"},
	{"windows", "focus-ring-theme", OPT_BOOL, "true", 0, 0, 0, "Theme colour",
	 "The accent colour of the theme (Appearance)", NULL, "Focus ring", "windows.focus-ring"},
	{"windows", "focus-ring-color", OPT_COLOR, "#7fc8ff", 0, 0, 0, "Colour", NULL, NULL, "Focus ring",
	 "windows.focus-ring=true&windows.focus-ring-theme=false"},
	{"windows", "focus-ring-inactive-color", OPT_COLOR, "#505050", 0, 0, 0, "Colour on other monitors",
	 "The focused window of a monitor you're not using", NULL, "Focus ring", "windows.focus-ring"},

	{"windows", "border", OPT_BOOL, "false", 0, 0, 0, "Border",
	 "Outline around every window, not just the focused one", NULL, "Border", NULL},
	{"windows", "border-width", OPT_INT, "4", 1, 16, 1, "Width", NULL, "px", "Border", "windows.border"},
	{"windows", "border-active-color", OPT_COLOR, "#ffc87f", 0, 0, 0, "Focused window", NULL, NULL, "Border", "windows.border"},
	{"windows", "border-inactive-color", OPT_COLOR, "#505050", 0, 0, 0, "Other windows", NULL, NULL, "Border", "windows.border"},

	{"windows", "ring-behind-transparent", OPT_BOOL, "false", 0, 0, 0, "Fill behind transparent windows",
	 "Off: transparent windows (like FHI) show what's behind them. On: niri's default, the ring "
	 "colour fills in behind them", NULL, "Look", NULL},
	{"windows", "corner-radius", OPT_INT, "0", 0, 32, 1, "Rounded corners",
	 "Rounds the window, focus ring and border; 0 = as the app draws itself", "px", "Look", NULL},
	{"windows", "shadows", OPT_BOOL, "false", 0, 0, 0, "Shadows", "Drop shadows under windows", NULL, "Look", NULL},
	{"windows", "gaps", OPT_INT, "16", 0, 64, 1, "Gaps", "Space between windows and around the screen edge", "px", "Look", NULL},

	{"windows", "focus-follows-mouse", OPT_BOOL, "false", 0, 0, 0, "Focus follows the mouse",
	 "Focus a window by moving the pointer over it, without clicking", NULL, "Behaviour", NULL},

	{"animations", "enabled", OPT_BOOL, "true", 0, 0, 0, "Animations", NULL, NULL, "Animations", NULL},
	{"animations", "slowdown", OPT_DOUBLE, "1.0", 0.25, 3.0, 0.05, "Duration",
	 "1 = normal; lower is faster, higher is slower", "×", "Animations", "animations.enabled"},
	{"animations", "effect", OPT_CHOICE, "none", 0, 0, 0, "Effect",
	 "How windows open, close and minimise. Packages add more to this list", NULL, "Windows", "animations.enabled",
	 "none=lnome's own"},
	{"animations", "minimize", OPT_BOOL, "true", 0, 0, 0, "Minimise into the dock",
	 "Off: a minimised window just disappears", NULL, "Windows", "animations.enabled"},
	// The shell's own (lnome-shell: motion.rs).
	{"animations", "menus", OPT_BOOL, "true", 0, 0, 0, "Top bar menus",
	 "They grow out of their pill and shrink back into it", NULL, "Top bar and apps", "animations.enabled"},
	{"animations", "app-pages", OPT_BOOL, "true", 0, 0, 0, "Pages of Show Apps", "They slide from one to the next", NULL,
	 "Top bar and apps", "animations.enabled"},

	{"hotkeys", "at-login", OPT_BOOL, "false", 0, 0, 0, "Show the important ones after logging in",
	 "Super+Shift+/ shows them any time", NULL, "At login", NULL},

	{"dock", "position", OPT_CHOICE, "left", 0, 0, 0, "Position", "The edge of the screen it's on", NULL, "Dock", NULL,
	 "left=Left|bottom=Bottom|right=Right"},
	{"dock", "icon-size", OPT_SCALE, "48", 24, 96, 4, "Icon size", "They get smaller when there isn't room for all", "px",
	 "Dock", NULL},
	{"dock", "autohide", OPT_BOOL, "true", 0, 0, 0, "Hide automatically",
	 "Slides away until the pointer touches the screen edge", NULL, "Dock", NULL},
	{"dock", "hide-delay", OPT_INT, "350", 0, 3000, 50, "Hide after",
	 "How long the dock stays after the pointer leaves it", "ms", "Dock", "dock.autohide"},
	{"dock", "running-dots", OPT_BOOL, "true", 0, 0, 0, "Running indicators",
	 "Dots next to apps that have windows open", NULL, "Dock", NULL},

	{"topbar", "enabled", OPT_BOOL, "true", 0, 0, 0, "Show the top bar", "Clock and status pills", NULL, "Top bar", NULL},
	{"topbar", "reserve-space", OPT_BOOL, "true", 0, 0, 0, "Keep windows below it",
	 "Off: maximized windows go under the pills", NULL, "Top bar", "topbar.enabled"},
	{"topbar", "hide-over-windows", OPT_BOOL, "true", 0, 0, 0, "Hide when a window is under it",
	 "Like the dock: slides away while a window reaches under the pills, so they don't sit on its close and "
	 "minimise buttons. Touch the top edge to bring it back",
	 NULL, "Top bar", "topbar.enabled=true&topbar.reserve-space=false"},
	{"topbar", "clock", OPT_BOOL, "true", 0, 0, 0, "Time", NULL, NULL, "Clock", "topbar.enabled"},
	{"topbar", "clock-24h", OPT_BOOL, "true", 0, 0, 0, "24-hour time", "Off: 8:05 PM", NULL, "Clock", "topbar.clock"},
	{"topbar", "clock-seconds", OPT_BOOL, "false", 0, 0, 0, "Seconds", NULL, NULL, "Clock", "topbar.clock"},
	{"topbar", "date", OPT_BOOL, "true", 0, 0, 0, "Date", NULL, NULL, "Clock", "topbar.enabled"},
	{"topbar", "date-format", OPT_CHOICE, "weekday-day-month", 0, 0, 0, "Date format", NULL, NULL, "Clock", "topbar.date",
	 "weekday-day-month=%a %e %b|day-month=%e %b|long=%A %e %B|weekday=%A|numeric=%d/%m|numeric-year=%d/%m/%Y|iso=%Y-%m-%d|us=%m/%d/%Y"},
	{"topbar", "layout", OPT_BOOL, "true", 0, 0, 0, "Keyboard layout", NULL, NULL, "Status pill", "topbar.enabled"},
	{"topbar", "volume", OPT_BOOL, "true", 0, 0, 0, "Volume", NULL, NULL, "Status pill", "topbar.enabled"},
	{"topbar", "volume-percent", OPT_BOOL, "true", 0, 0, 0, "Volume percentage", NULL, NULL, "Status pill", "topbar.volume"},
	{"topbar", "network", OPT_BOOL, "true", 0, 0, 0, "Network", NULL, NULL, "Status pill", "topbar.enabled"},
	{"topbar", "network-name", OPT_BOOL, "true", 0, 0, 0, "Wi-Fi network name", "Off: just the signal icon", NULL,
	 "Status pill", "topbar.network"},
	{"topbar", "battery", OPT_BOOL, "true", 0, 0, 0, "Battery", NULL, NULL, "Status pill", "topbar.enabled"},
	{"topbar", "battery-percent", OPT_BOOL, "true", 0, 0, 0, "Battery percentage", NULL, NULL, "Status pill", "topbar.battery"},
	{"topbar", "battery-time", OPT_BOOL, "true", 0, 0, 0, "Battery time left",
	 "Hours and minutes until empty (or until full while charging)", NULL, "Status pill", "topbar.battery"},
	{"topbar", "cpu", OPT_BOOL, "false", 0, 0, 0, "CPU usage", "All cores together, updated every 2 seconds", NULL,
	 "Status pill", "topbar.enabled"},
	{"topbar", "ram", OPT_BOOL, "false", 0, 0, 0, "Memory usage", "RAM in use", NULL, "Status pill", "topbar.enabled"},
	{"topbar", "disk", OPT_BOOL, "false", 0, 0, 0, "Disk usage", "Space used on the system disk (/)", NULL, "Status pill",
	 "topbar.enabled"},
	{"topbar", "notifications", OPT_CHOICE, "dot", 0, 0, 0, "Unread notifications",
	 "Click it (or the clock) for the list", NULL, "Notifications", "topbar.enabled",
	 "dot=A dot next to the clock|pill=Their own pill, with a bell"},
	{"topbar", "notification-seconds", OPT_INT, "5", 1, 60, 1, "Pop-up time",
	 "How long a new notification shows before it goes into the list. Critical ones stay until closed; "
	 "the pointer on one keeps it", "s", "Notifications", NULL},

	{"multitasking", "hot-corner", OPT_CHOICE, "top-left", 0, 0, 0, "Hot corner",
	 "Push the pointer into it to see all windows and workspaces", NULL, "Overview", NULL,
	 "off=Off|top-left=Top left|top-right=Top right|bottom-left=Bottom left|bottom-right=Bottom right"},
	{"multitasking", "alt-tab", OPT_BOOL, "true", 0, 0, 0, "Alt+Tab switches windows", "Super+Tab too", NULL, "Switching", NULL},
	{"multitasking", "alt-tab-scope", OPT_CHOICE, "all", 0, 0, 0, "It shows", NULL, NULL, "Switching", "multitasking.alt-tab",
	 "all=All windows|output=This monitor's|workspace=This workspace's"},
	{"multitasking", "back-and-forth", OPT_BOOL, "false", 0, 0, 0, "Back to the last workspace",
	 "Going to the workspace you're already on takes you to the one before", NULL, "Switching", NULL},
	{"multitasking", "warp", OPT_BOOL, "false", 0, 0, 0, "The pointer follows",
	 "It jumps to the window you switch to with the keyboard", NULL, "Switching", NULL},
	{"multitasking", "width", OPT_CHOICE, "default", 0, 0, 0, "New windows' width", NULL, NULL, "Tiled windows", NULL,
	 "default=Half|third=A third|two-thirds=Two thirds|full=The whole screen|own=As the app likes"},
	{"multitasking", "center", OPT_CHOICE, "never", 0, 0, 0, "Move the focused one to the middle", NULL, NULL, "Tiled windows", NULL,
	 "never=No|on-overflow=When it doesn't fit next to the last one|always=Always"},
	{"multitasking", "center-single", OPT_BOOL, "false", 0, 0, 0, "Alone, in the middle",
	 "A window that's the only one goes to the middle of the screen", NULL, "Tiled windows", NULL},

	{"nightlight", "enabled", OPT_BOOL, "false", 0, 0, 0, "Night Light", "Warmer colours in the evening, easier on the eyes", NULL,
	 "Night Light", NULL},
	{"nightlight", "schedule", OPT_CHOICE, "sun", 0, 0, 0, "When", NULL, NULL, "Night Light", "nightlight.enabled",
	 "sun=Sunset to sunrise|times=At set times|always=Always"},
	{"nightlight", "from", OPT_TIME, "20:00", 0, 0, 0, "From", NULL, NULL, "Night Light", "nightlight.schedule=times&nightlight.enabled=true"},
	{"nightlight", "to", OPT_TIME, "06:00", 0, 0, 0, "To", NULL, NULL, "Night Light", "nightlight.schedule=times&nightlight.enabled=true"},
	{"nightlight", "temperature", OPT_SCALE, "3700", 1700, 6000, 100, "Colour", "Lower is warmer. Moving it shows it for a moment", "K",
	 "Night Light", "nightlight.enabled"},
	{"nightlight", "look", OPT_BOOL, "false", 0, 0, 0, "Its own theme and wallpaper",
	 "Blue turns muddy in warm light. Set both up in Appearance and Wallpaper: Day or Night, at the top", NULL,
	 "Night Light", "nightlight.enabled"},

	{"notifications", "lock-screen", OPT_CHOICE, "apps", 0, 0, 0, "On the lock screen", NULL, NULL, "Notifications", NULL,
	 "off=Nothing|apps=Which apps|full=What they say"},
	{"notifications", "sound", OPT_BOOL, "false", 0, 0, 0, "Sound", "Not in Do Not Disturb", NULL, "Notifications", NULL},
	{"notifications", "sound-volume", OPT_SCALE, "60", 5, 100, 5, "How loud", NULL, "%", "Notifications", "notifications.sound"},

	{"idle", "lock-after", OPT_INT, "5", 0, 240, 1, "Lock the screen after",
	 "Minutes without input; 0 = never", "min", "When idle", NULL},
	{"idle", "screen-off-after", OPT_INT, "10", 0, 240, 1, "Turn the screens off after",
	 "Minutes without input; 0 = never", "min", "When idle", NULL},
	{"idle", "lock-before-suspend", OPT_BOOL, "true", 0, 0, 0, "Lock before suspending",
	 "So the computer wakes up locked", NULL, "When idle", NULL},

	// low-battery and auto-saver: read by lnome-dialogs (battery.c); the rest by idle.c and the KDL.
	{"power", "low-battery", OPT_INT, "20", 0, 50, 5, "Warn when the battery is low",
	 "And always at 10 % and 5 %", "%", "Low battery", NULL},
	{"power", "auto-saver", OPT_BOOL, "false", 0, 0, 0, "Power saver when low",
	 "From the first warning until it's plugged in", NULL, "Low battery", NULL},
	{"power", "dim", OPT_BOOL, "true", 0, 0, 0, "Dim the screen",
	 "The laptop's screen, shortly before it locks or turns off (those times are in Lock & Idle)", NULL,
	 "When idle", NULL},
	{"power", "suspend-battery", OPT_INT, "0", 0, 240, 5, "Suspend on battery after",
	 "Minutes without input; 0 = never", "min", "When idle", NULL},
	{"power", "suspend-plugged", OPT_INT, "0", 0, 240, 5, "Suspend when plugged in after",
	 "Minutes without input; 0 = never", "min", "When idle", NULL},
	{"power", "button", OPT_CHOICE, "ask", 0, 0, 0, "Power button", "What pressing it does", NULL, "Power button", NULL,
	 "ask=Asks to power off|suspend=Suspends|nothing=Nothing"},

	// [wallpaper]: read by lnome-wallpaper (it watches this file). "file" is set by the chooser
	// on the Wallpaper page; no file = GNOME's wallpaper.
	// Generated wallpapers: worked out from a few numbers on the graphics card, by niri (Normal,
	// Dithered) or, in ASCII, by lnome-wallpaper once per character (text mode). Each one's
	// settings show up when it's picked.
	{"wallpaper", "generated", OPT_CHOICE, "none", 0, 0, 0, "Generated wallpaper",
	 "Instead of the picture above. Worked out by the graphics card, and always moving (kind to OLED screens). "
	 "Every frame costs the compositor about the same, so the frame rate is what decides the cost; ASCII is "
	 "the lightest style. See What it costs at the bottom", NULL, "Generated", NULL,
	 "none=Off (show the picture above)|blackhole=Black hole|aurora=Aurora|nebula=Nebula|starfield=Starfield|"
	 "plasma=Plasma|meadow=Grassy field|hands=Creation of Adam"},
	{"wallpaper", "hands-random", OPT_BOOL, "false", 0, 0, 0, "Random angle",
	 "The hands come from somewhere else each time", NULL, "Generated", "wallpaper.generated=hands"},
	{"wallpaper", "hands-angle", OPT_INT, "0", 0, 360, 5, "Angle", "0 = from left and right, 90 = from below and above",
	 "°", "Generated", "wallpaper.generated=hands&wallpaper.hands-random=false", NULL},
	{"wallpaper", "hands-background", OPT_CHOICE, "color", 0, 0, 0, "Background", NULL, NULL, "Generated",
	 "wallpaper.generated=hands", "color=A colour|picture=The picture chosen above"},
	{"wallpaper", "hands-color", OPT_COLOR, "#c5c1b7", 0, 0, 0, "Background colour", NULL, NULL, "Generated",
	 "wallpaper.generated=hands&wallpaper.hands-background=color", NULL},
	{"wallpaper", "meadow-clock", OPT_BOOL, "false", 0, 0, 0, "Time of day follows the clock",
	 "The sun rises at 6 and sets at 18", NULL, "Generated", "wallpaper.generated=meadow"},
	{"wallpaper", "meadow-hour", OPT_DOUBLE, "10", 0, 24, 0.5, "Time of day",
	 "The hour: 6 = sunrise, 12 = noon, 18 = sunset, 0 = midnight", "h", "Generated",
	 "wallpaper.generated=meadow&wallpaper.meadow-clock=false", NULL},
	{"wallpaper", "meadow-grass", OPT_CHOICE, "green", 0, 0, 0, "Grass colour", NULL, NULL, "Generated",
	 "wallpaper.generated=meadow",
	 "green=Green|spring=Spring green|deep=Deep green|wheat=Wheat|autumn=Autumn red|lavender=Lavender|pink=Pink|"
	 "silver=Silver|own=My colour"},
	{"wallpaper", "meadow-own", OPT_COLOR, "#5f9a32", 0, 0, 0, "My colour", NULL, NULL, "Generated",
	 "wallpaper.generated=meadow&wallpaper.meadow-grass=own", NULL},
	{"wallpaper", "meadow-wind", OPT_INT, "100", 0, 250, 10, "Wind", "0 = still, 100 = a breeze, 250 = a gale", "%",
	 "Generated", "wallpaper.generated=meadow", NULL},
	{"wallpaper", "meadow-clouds", OPT_INT, "100", 0, 175, 25, "Clouds", "0 = a clear sky", "%", "Generated",
	 "wallpaper.generated=meadow", NULL},
	{"wallpaper", "blackhole-color", OPT_CHOICE, "gold", 0, 0, 0, "Disk colour", NULL, NULL, "Generated",
	 "wallpaper.generated=blackhole", "gold=Gold|white=White-hot|blue=Blue|ember=Ember red"},
	{"wallpaper", "bh-size", OPT_INT, "100", 30, 300, 10, "Size", "How close the camera is", "%", "Generated",
	 "wallpaper.generated=blackhole", NULL},
	{"wallpaper", "bh-x", OPT_INT, "50", 0, 100, 5, "Position across", "0 = left edge, 100 = right edge", "%",
	 "Generated", "wallpaper.generated=blackhole", NULL},
	{"wallpaper", "bh-y", OPT_INT, "50", 0, 100, 5, "Position down", "0 = top, 100 = bottom", "%", "Generated",
	 "wallpaper.generated=blackhole", NULL},
	{"wallpaper", "bh-tilt", OPT_INT, "5", 1, 60, 1, "Viewing angle", "How far above the disk you look from",
	 "°", "Generated", "wallpaper.generated=blackhole", NULL},
	{"wallpaper", "aurora-color", OPT_CHOICE, "green", 0, 0, 0, "Colours", NULL, NULL, "Generated",
	 "wallpaper.generated=aurora", "green=Green and violet|teal=Teal and blue|pink=Pink and purple|fire=Gold and red"},
	{"wallpaper", "nebula-color", OPT_CHOICE, "violet", 0, 0, 0, "Colours", NULL, NULL, "Generated",
	 "wallpaper.generated=nebula", "violet=Violet|teal=Teal|crimson=Crimson|gold=Gold"},
	{"wallpaper", "plasma-color", OPT_CHOICE, "sunset", 0, 0, 0, "Colours", NULL, NULL, "Generated",
	 "wallpaper.generated=plasma", "sunset=Sunset|ocean=Ocean|neon=Neon|candy=Candy"},
	{"wallpaper", "gen-scale", OPT_INT, "100", 25, 400, 25, "Shape size", "Bigger = broader, slower-looking shapes",
	 "%", "Generated", "wallpaper.generated=nebula,plasma", NULL},
	{"wallpaper", "gen-stars", OPT_INT, "100", 0, 300, 10, "Stars", "0 = no stars", "%", "Generated",
	 "wallpaper.generated=blackhole,aurora,nebula,starfield,meadow", NULL},
	{"wallpaper", "gen-speed", OPT_INT, "100", 10, 400, 10, "Speed", NULL, "%", "Generated",
	 "wallpaper.generated!=none", NULL},
	{"wallpaper", "gen-drift", OPT_BOOL, "true", 0, 0, 0, "Drift slowly",
	 "Moves the whole picture a few pixels over minutes, so nothing stays on the same pixels (OLED care)", NULL,
	 "Generated", "wallpaper.generated!=none"},

	{"wallpaper", "style", OPT_CHOICE, "normal", 0, 0, 0, "Style", NULL, NULL, "Look", NULL,
	 "normal=Normal|dither=Dithered (limited palette)|ascii=ASCII, true colour"},
	{"wallpaper", "fps", OPT_INT, "30", 0, 120, 1, "Frame rate",
	 "Animations, videos and generated wallpapers (ASCII has its own below). 0 = the video's own rate. Every "
	 "frame costs the compositor about the same, however little changed",
	 "fps", "Look", NULL},
	{"wallpaper", "fit", OPT_CHOICE, "fill", 0, 0, 0, "Fit", NULL, NULL, "Look", "wallpaper.generated=none",
	 "fill=Fill the screen (crop)|fit=Whole picture (black bars)|stretch=Stretch"},
	{"wallpaper", "resolution", OPT_INT, "100", 5, 100, 5, "Render resolution",
	 "Share of the screen's pixels that are actually drawn. At a quarter of the "
	 "video's pixels or less, a video is pre-rendered once at that size and then costs almost nothing",
	 "%", "Quality and cost", "wallpaper.style=normal&wallpaper.generated=none"},
	{"wallpaper", "sharp", OPT_BOOL, "false", 0, 0, 0, "Sharp pixels",
	 "Low resolutions upscaled as crisp blocks (pixel art) instead of smoothed. Smooth is free (GPU); sharp "
	 "costs a little CPU", NULL, "Quality and cost", "wallpaper.style=normal&wallpaper.generated=none"},
	{"wallpaper", "hardware-decode", OPT_BOOL, "false", 0, 0, 0, "Hardware video decoding",
	 "Decode on the graphics card: less CPU for big videos, about 80 MB more memory. Pre-rendered videos "
	 "don't need it", NULL, "Quality and cost", "wallpaper.generated=none"},
	{"wallpaper", "pause-on-battery", OPT_BOOL, "false", 0, 0, 0, "Pause on battery",
	 "Keep the current frame while unplugged", NULL, "Quality and cost", NULL},
	{"wallpaper", "slow-in-saver", OPT_BOOL, "true", 0, 0, 0, "Slower in power saver",
	 "24 frames a second at most while Power Saver is on", NULL, "Quality and cost", NULL},
	{"wallpaper", "stop-below", OPT_INT, "25", 0, 100, 5, "Stop when the battery is low",
	 "Unplugged and below this charge (%), it keeps its current frame. 0: never", NULL,
	 "Quality and cost", NULL},

	{"wallpaper", "pixel-size", OPT_INT, "3", 1, 32, 1, "Pixel size",
	 "How big each dithered pixel is, in screen pixels. For pictures and videos, bigger is cheaper (the work "
	 "shrinks with the square of this). A generated scene costs the same at every size for now", "px",
	 "Dithered style", "wallpaper.style=dither"},
	{"wallpaper", "dither", OPT_CHOICE, "bayer8", 0, 0, 0, "Pattern", NULL, NULL, "Dithered style", "wallpaper.style=dither",
	 "bayer8=Ordered 8×8 (steady in motion)|bayer4=Ordered 4×4 (coarser)|diffusion=Error diffusion (best "
	 "for still pictures, busy in motion)|none=None (posterize, cheapest in motion)"},

	// Used by Dithered, and by ASCII with Colour = Palette. Picking a preset, changing the number
	// of colours or editing My palette also switches "Colours from" (main.c).
	{"wallpaper", "palette-source", OPT_CHOICE, "auto", 0, 0, 0, "Colours from",
	 "For Dithered, and ASCII with Colour set to Palette", NULL, "Palette", "wallpaper.style=dither|wallpaper.style=ascii&wallpaper.ascii-color=palette",
	 "auto=The picture itself (built automatically)|preset=A preset palette|custom=My palette (edit below)"},
	{"wallpaper", "colors", OPT_INT, "16", 2, 256, 1, "Number of colours",
	 "For a palette built from the picture. It's learnt from the first frames, then kept. Fewer colours = "
	 "less changes from frame to frame = less work for the compositor",
	 "colours", "Palette",
	 "wallpaper.style=dither&wallpaper.palette-source=auto|wallpaper.style=ascii&wallpaper.ascii-color=palette&wallpaper.palette-source=auto"},
	{"wallpaper", "palette", OPT_CHOICE, "pico8", 0, 0, 0, "Preset", NULL, NULL, "Palette",
	 "wallpaper.style=dither&wallpaper.palette-source=preset|wallpaper.style=ascii&wallpaper.ascii-color=palette&wallpaper.palette-source=preset",
	 "mono=1-bit black and white|gray4=4 greys|gameboy=Game Boy greens|cga=CGA (cyan, magenta)|"
	 "pico8=PICO-8 (16)|ega=EGA (16)|sepia=Sepia (7)|rgb8=8 colours|rgb64=64 colours|rgb512=512 colours"},

	{"wallpaper", "columns", OPT_INT, "160", 20, 400, 10, "Characters across",
	 "How many characters fit across the screen; each is twice as tall as wide. Fewer = bigger letters and "
	 "less work (the picture is worked out once per character)", "characters", "ASCII style", "wallpaper.style=ascii"},
	{"wallpaper", "charset", OPT_CHOICE, "classic", 0, 0, 0, "Characters", NULL, NULL, "ASCII style", "wallpaper.style=ascii",
	 "classic=Classic  . : - = + * # @|detailed=Detailed (70 characters)|blocks=Shaded blocks ░ ▒ ▓ █|"
	 "binary=Binary 0 1"},
	{"wallpaper", "ascii-color", OPT_CHOICE, "true", 0, 0, 0, "Colour", NULL, NULL, "ASCII style", "wallpaper.style=ascii",
	 "true=True colour|palette=Palette (see Palette above)|green=Green phosphor|amber=Amber phosphor|white=White"},
	{"wallpaper", "ascii-bg", OPT_BOOL, "false", 0, 0, 0, "Tinted background",
	 "Fill each character's cell with a dark shade of its colour", NULL, "ASCII style", "wallpaper.style=ascii"},
	// Text mode (lnome-wallpaper cells.c): a generated scene in ASCII, like a real text terminal.
	{"wallpaper", "ascii-fps", OPT_INT, "12", 1, 60, 1, "Frame rate of a generated scene",
	 "Characters move in steps, so a dozen a second looks as smooth as more. Each frame costs the compositor "
	 "about the same however few characters changed: this is the biggest saving. Power Saver caps it at 24",
	 "fps", "ASCII style", "wallpaper.style=ascii&wallpaper.generated!=none"},
	{"wallpaper", "ascii-steadiness", OPT_INT, "20", 0, 50, 5, "Steadiness",
	 "How far a character's brightness must move past the next one before it changes, in % of a step. Higher "
	 "= calmer and fewer redraws; 0 = every change shows. Fading to black always shows", "%", "ASCII style",
	 "wallpaper.style=ascii&wallpaper.generated!=none"},

	// Read by lnome-recorder each time a recording starts (Print, then Record).
	{"recording", "format", OPT_CHOICE, "webm", 0, 0, 0, "Format",
	 "WebM plays in browsers and on the web; MP4 and MOV almost everywhere", NULL, "Video", NULL,
	 "webm=WebM (VP8, Opus)|mp4=MP4 (H.264, AAC)|mkv=MKV (H.264, Opus)|mov=MOV (H.264, AAC)"},
	{"recording", "scale", OPT_CHOICE, "100", 0, 0, 0, "Resolution",
	 "Of the screen or area being recorded; smaller makes smaller files", NULL, "Video", NULL,
	 "100=Full size|75=75 %|67=Two thirds|50=Half|33=A third|25=A quarter"},
	{"recording", "frame-rate", OPT_CHOICE, "30", 0, 0, 0, "Frame rate", NULL, NULL, "Video", NULL,
	 "15=15 fps|24=24 fps|30=30 fps|60=60 fps"},
	{"recording", "quality", OPT_CHOICE, "medium", 0, 0, 0, "Quality", "Higher is sharper, and bigger", NULL,
	 "Video", NULL, "low=Low (small files)|medium=Medium|high=High"},
	{"recording", "encoder", OPT_CHOICE, "auto", 0, 0, 0, "Encoder",
	 "Automatic uses the graphics card for H.264 when it can (NVIDIA), else the processor", NULL, "Video",
	 "recording.format!=webm", "auto=Automatic|software=Processor only"},
	{"recording", "audio", OPT_CHOICE, "desktop", 0, 0, 0, "Sound", "Recorded along with the screen", NULL,
	 "Sound", NULL, "none=None|desktop=Desktop sound|mic=Microphone|both=Desktop sound and microphone"},

	// Read by lnome-shell (style.rs): the top bar's pills and the dock only.
	{"style", "shape", OPT_CHOICE, "pill", 0, 0, 0, "Shape", NULL, NULL, "Top bar pills and dock", NULL,
	 "pill=Pill (rounded ends)|angular=Angular (slanted, with an offset plate)|chamfer=Chamfered corners|"
	 "square=Square|fade=Fade in from the screen edge (no pills)|brush=Brush stroke"},
	{"style", "brush", OPT_CHOICE, "ink", 0, 0, 0, "Brush", NULL, NULL, "Top bar pills and dock", "style.shape=brush",
	 "ink=Flat ink (even, like sumi-e)|dry=Dry brush (bristle streaks, runs dry)"},
	// The times come from lnome-shell's style::tests::cost (top bar with three pills plus the dock, at
	// 100 %, then 200 % scale); measure again when a material changes.
	{"style", "material", OPT_CHOICE, "flat", 0, 0, 0, "Material",
	 "Times: one redraw of the top bar and the dock at 100 % scale (200 % in brackets); \"per move\" ones "
	 "redraw as the pointer moves over them. A new size or setting draws everything from scratch once: "
	 "5–13 ms (16–32 ms)",
	 NULL, "Top bar pills and dock", NULL,
	 "flat=Flat colour · 0.5 ms (2)|glass=Glass · 1.6 ms per move (6.5)|"
	 "holo=Holographic · 2–3 ms per move (5–10)|gold=Gold leaf · 1 ms per move (4)|"
	 "dots=Dot matrix · 0.8 ms per move (3.3)|metal=Brushed metal · 0.3 ms (1.3)|"
	 "neon=Neon (the accent colour) · 0.6 ms (2.4)|carbon=Carbon fibre · 0.5 ms (2)"},
	{"style", "holo", OPT_CHOICE, "foil", 0, 0, 0, "Holographic kind", NULL, NULL, "Top bar pills and dock",
	 "style.material=holo",
	 "foil=Trading card foil (rainbow all over) · 3.2 ms (9.6)|"
	 "cd=CD (silver, rainbow bands along the light) · 1.9 ms (5.2)"},
	{"style", "tint", OPT_INT, "0", 0, 100, 5, "Tint",
	 "Moves the material's colours towards the colour below, keeping its shine and texture", "%",
	 "Tint", NULL},
	{"style", "tint-with", OPT_CHOICE, "accent", 0, 0, 0, "Towards", NULL, NULL, "Tint", NULL,
	 "accent=The theme's accent|panel=The theme's bar colour|custom=Own colour"},
	{"style", "tint-color", OPT_COLOR, "#3584e4", 0, 0, 0, "Colour", NULL, NULL, "Tint", "style.tint-with=custom"},

	// Drawn by niri under the pointer (settings.kdl: cursor { glow / shadow }).
	{"cursor", "size", OPT_SCALE, "24", 16, 96, 4, "Size", "Apps already open may keep the old one", "px", "Pointer", NULL},
	{"cursor", "glow", OPT_BOOL, "false", 0, 0, 0, "Glow", "A soft light around the pointer", NULL, "Glow", NULL},
	{"cursor", "glow-size", OPT_INT, "48", 12, 200, 4, "Size", NULL, "px", "Glow", "cursor.glow"},
	{"cursor", "glow-strength", OPT_INT, "30", 5, 100, 5, "Brightness", NULL, "%", "Glow", "cursor.glow"},
	{"cursor", "glow-theme", OPT_BOOL, "true", 0, 0, 0, "Theme colour", "The theme's accent (Appearance)", NULL,
	 "Glow", "cursor.glow"},
	{"cursor", "glow-color", OPT_COLOR, "#ffffff", 0, 0, 0, "Colour", NULL, NULL, "Glow",
	 "cursor.glow=true&cursor.glow-theme=false"},
	{"cursor", "shadow", OPT_BOOL, "false", 0, 0, 0, "Shadow", "The pointer casts a soft shadow", NULL, "Shadow", NULL},
	{"cursor", "shadow-strength", OPT_INT, "40", 5, 100, 5, "Darkness", NULL, "%", "Shadow", "cursor.shadow"},
	{"cursor", "shadow-offset", OPT_INT, "3", 0, 16, 1, "Distance", NULL, "px", "Shadow", "cursor.shadow"},
	{"cursor", "shadow-softness", OPT_INT, "3", 0, 16, 1, "Softness", NULL, "px", "Shadow", "cursor.shadow"},

	// Into settings.kdl's input { mouse / touchpad / keyboard }, each replacing config.kdl's.
	{"mouse", "speed", OPT_SCALE, "0", -100, 100, 5, "Speed", NULL, NULL, "Pointer", NULL},
	{"mouse", "accel", OPT_CHOICE, "default", 0, 0, 0, "Acceleration",
	 "Flat moves the pointer as far as the mouse, however fast: better for games", NULL, "Pointer", NULL,
	 "default=Automatic|adaptive=Faster moves go further|flat=Flat"},
	{"mouse", "left-handed", OPT_BOOL, "false", 0, 0, 0, "Left-handed", "Swaps the left and right buttons", NULL,
	 "Buttons", NULL},
	{"mouse", "middle-emulation", OPT_BOOL, "false", 0, 0, 0, "Both buttons for the middle one",
	 "Left and right pressed together are a middle click", NULL, "Buttons", NULL},
	{"mouse", "natural-scroll", OPT_BOOL, "false", 0, 0, 0, "Natural scrolling", "What's on the screen moves with the wheel",
	 NULL, "Scrolling", NULL},
	{"mouse", "scroll-speed", OPT_INT, "100", 10, 500, 10, "Speed", NULL, "%", "Scrolling", NULL},
	{"mouse", "button-scroll", OPT_BOOL, "false", 0, 0, 0, "Scroll by holding the middle button",
	 "And moving the mouse. A short press is still a middle click", NULL, "Scrolling", NULL},

	{"touchpad", "enabled", OPT_CHOICE, "on", 0, 0, 0, "Touchpad", NULL, NULL, "Touchpad", NULL,
	 "on=On|mouse=Off while a mouse is plugged in|off=Off"},
	{"touchpad", "dwt", OPT_BOOL, "false", 0, 0, 0, "Off while typing", "A palm on it does nothing", NULL, "Touchpad", NULL},
	{"touchpad", "speed", OPT_SCALE, "0", -100, 100, 5, "Pointer speed", NULL, NULL, "Touchpad", NULL},
	{"touchpad", "accel", OPT_CHOICE, "default", 0, 0, 0, "Acceleration", NULL, NULL, "Touchpad", NULL,
	 "default=Automatic|adaptive=Faster moves go further|flat=Flat"},
	{"touchpad", "tap", OPT_BOOL, "false", 0, 0, 0, "Tap to click", "One finger: left, two: right, three: middle", NULL,
	 "Clicking", NULL},
	{"touchpad", "drag", OPT_BOOL, "true", 0, 0, 0, "Tap and drag", "Tap, then touch again and move", NULL, "Clicking",
	 "touchpad.tap"},
	{"touchpad", "drag-lock", OPT_BOOL, "false", 0, 0, 0, "Keep dragging", "Lifting the finger for a moment doesn't let go",
	 NULL, "Clicking", "touchpad.drag"},
	{"touchpad", "click", OPT_CHOICE, "default", 0, 0, 0, "Right click", "When pressing it down", NULL, "Clicking", NULL,
	 "default=Automatic|fingers=With two fingers|areas=In the bottom right corner"},
	{"touchpad", "left-handed", OPT_BOOL, "false", 0, 0, 0, "Left-handed", "Swaps the left and right clicks", NULL, "Clicking",
	 NULL},
	{"touchpad", "natural-scroll", OPT_BOOL, "true", 0, 0, 0, "Natural scrolling", "What's on the screen moves with the fingers",
	 NULL, "Scrolling", NULL},
	{"touchpad", "scroll", OPT_CHOICE, "default", 0, 0, 0, "Scroll", NULL, NULL, "Scrolling", NULL,
	 "default=Automatic|two-finger=With two fingers|edge=Along the edge|no-scroll=Never"},
	{"touchpad", "scroll-speed", OPT_INT, "100", 10, 500, 10, "Speed", NULL, "%", "Scrolling", NULL},

	// [keyboard] layouts is keyboard.c's.
	{"keyboard", "per-window", OPT_BOOL, "false", 0, 0, 0, "A layout for each window", "Every window remembers its own", NULL,
	 "Switching layouts", NULL},
	{"keyboard", "switch", OPT_CHOICE, "none", 0, 0, 0, "Also switch with", "Besides Super+Space", NULL, "Switching layouts", NULL,
	 "none=Nothing else|alt-shift=Alt+Shift|ctrl-shift=Ctrl+Shift|shifts=Both Shift keys"},
	{"keyboard", "caps", OPT_CHOICE, "default", 0, 0, 0, "Caps Lock key", NULL, NULL, "Special keys", NULL,
	 "default=Caps Lock|escape=Escape|swap=Swapped with Escape|ctrl=Ctrl|backspace=Backspace|none=Does nothing"},
	{"keyboard", "compose", OPT_CHOICE, "none", 0, 0, 0, "Compose key",
	 "Press it, then two characters that make a third: e and ' for é", NULL, "Special keys", NULL,
	 "none=None|ralt=Right Alt|rctrl=Right Ctrl|rwin=Right Super|menu=Menu"},
	{"keyboard", "numlock", OPT_BOOL, "false", 0, 0, 0, "Num Lock on at login", NULL, NULL, "Special keys", NULL},
	{"keyboard", "repeat-delay", OPT_INT, "600", 100, 2000, 50, "Repeat after", "How long a key is held before it repeats",
	 "ms", "Holding a key", NULL},
	{"keyboard", "repeat-rate", OPT_INT, "25", 1, 100, 1, "Repeat speed", NULL, "a second", "Holding a key", NULL},

	// [nowplaying]: lnome-shell's (media.rs). The third place, the desktop, is a widget.
	{"nowplaying", "pill", OPT_BOOL, "false", 0, 0, 0, "In the top bar",
	 "A pill in the left corner; click it for the cover, buttons and the visualiser", NULL, "Where", "topbar.enabled"},
	{"nowplaying", "menu", OPT_BOOL, "false", 0, 0, 0, "In the notification menu",
	 "On its right side, while there's something to play", NULL, "Where", NULL},

	{"nowplaying", "browsers", OPT_BOOL, "true", 0, 0, 0, "Web browsers too",
	 "Off: a video in the browser doesn't take the music's place", NULL, "Where", NULL},

	{"nowplaying", "pill-cover", OPT_CHOICE, "cover", 0, 0, 0, "Picture", "A record turns while it plays", NULL, "Pill", "nowplaying.pill",
	 "cover=Cover|record=Record|none=None"},
	{"nowplaying", "pill-wheel", OPT_CHOICE, "volume", 0, 0, 0, "Scrolling on it", NULL, NULL, "Pill", "nowplaying.pill",
	 "volume=Player's volume|system=Computer's volume|song=Next or previous song|nothing=Does nothing"},
	{"nowplaying", "pill-artist", OPT_BOOL, "false", 0, 0, 0, "Artist", "After the song's name", NULL, "Pill", "nowplaying.pill"},
	{"nowplaying", "pill-width", OPT_SCALE, "180", 60, 500, 10, "Longest name", NULL, "px", "Pill", "nowplaying.pill"},
	{"nowplaying", "pill-visualiser", OPT_BOOL, "false", 0, 0, 0, "Small visualiser", "Costs a little as long as something plays",
	 NULL, "Pill", "nowplaying.pill=true&nowplaying.visualiser!=off"},
	{"nowplaying", "pill-paused", OPT_BOOL, "true", 0, 0, 0, "Keep it when paused", NULL, NULL, "Pill", "nowplaying.pill"},
	{"nowplaying", "long-names", OPT_CHOICE, "hover", 0, 0, 0, "Longer names", NULL, NULL, "Pill", NULL,
	 "hover=Slide under the pointer|always=Always slide|cut=Are cut off"},

	{"nowplaying", "layout", OPT_CHOICE, "wide", 0, 0, 0, "Layout", "Of what the pill opens", NULL, "Opened", "nowplaying.pill",
	 "wide=Cover on the left|tall=Cover on top"},
	{"nowplaying", "cover", OPT_CHOICE, "cover", 0, 0, 0, "Picture", "Also in the notification menu", NULL, "Opened", NULL,
	 "cover=Cover|record=Record"},
	{"nowplaying", "volume", OPT_BOOL, "true", 0, 0, 0, "Volume", "The player's own, not the computer's", NULL, "Opened", NULL},

	{"nowplaying", "visualiser", OPT_CHOICE, "bars", 0, 0, 0, "Visualiser",
	 "Moves with what the computer plays; it listens only while you can see it, and never to the microphone", NULL, "Visualiser", NULL,
	 "bars=Bars|mirror=Mirrored bars|dots=Dots|wave=Wave|ring=Ring around the cover|off=Off"},
	{"nowplaying", "visualiser-colour", OPT_CHOICE, "cover", 0, 0, 0, "Colour", "Also of the buttons", NULL, "Visualiser", NULL,
	 "cover=From the cover|accent=Accent colour|text=Text colour"},
	{"nowplaying", "visualiser-fps", OPT_CHOICE, "30", 0, 0, 0, "Frames a second", "Also of a turning record; 60 is smoother and costs twice as much", NULL,
	 "Visualiser", NULL, "30=30|60=60"},

	// [popups]: the small pop-ups are lnome-shell's (osd.rs); usb and "Windows that ask" lnome-dialogs'.
	{"popups", "enabled", OPT_BOOL, "true", 0, 0, 0, "Small pop-ups",
	 "A short look at what just changed. They never take clicks or the keyboard", NULL, "Small pop-ups", NULL},

	{"popups", "design", OPT_CHOICE, "bar", 0, 0, 0, "Shape", "Every change here shows what it looks like", NULL, "Look", "popups.enabled",
	 "bar=Bar|compact=Small pill|tall=Tall|square=Square|line=Just a line"},
	{"popups", "position", OPT_CHOICE, "bottom", 0, 0, 0, "Position", NULL, NULL, "Look", "popups.enabled",
	 "bottom=Bottom|bottom-left=Bottom left|bottom-right=Bottom right|top=Top|top-left=Top left|top-right=Top right|left=Left|"
	 "right=Right|centre=Centre"},
	{"popups", "distance", OPT_INT, "40", 0, 400, 5, "Distance from the edge", NULL, "px", "Look", "popups.enabled"},
	{"popups", "size", OPT_SCALE, "100", 60, 200, 5, "Size", NULL, "%", "Look", "popups.enabled"},
	{"popups", "opacity", OPT_SCALE, "95", 20, 100, 5, "Opacity", "Lower is more see-through", "%", "Look", "popups.enabled"},
	{"popups", "background", OPT_CHOICE, "style", 0, 0, 0, "Background", NULL, NULL, "Look", "popups.enabled",
	 "style=Like the top bar|plain=Plain|none=None"},
	{"popups", "colour", OPT_CHOICE, "accent", 0, 0, 0, "Bar colour", NULL, NULL, "Look", "popups.enabled",
	 "accent=Accent colour|text=Text colour|own=Own colour"},
	{"popups", "own-colour", OPT_COLOR, "#7aa2f7", 0, 0, 0, "Own colour", NULL, NULL, "Look", "popups.colour=own"},
	{"popups", "bar", OPT_CHOICE, "smooth", 0, 0, 0, "Bar", NULL, NULL, "Look", "popups.enabled", "smooth=Smooth|segments=In steps"},
	{"popups", "number", OPT_BOOL, "true", 0, 0, 0, "Percentage", "The number next to the bar", NULL, "Look", "popups.enabled"},

	{"popups", "time", OPT_INT, "1200", 300, 10000, 100, "How long", NULL, "ms", "Behaviour", "popups.enabled"},
	{"popups", "animation", OPT_CHOICE, "fade", 0, 0, 0, "Comes and goes", NULL, NULL, "Behaviour", "popups.enabled",
	 "fade=Fading|slide=Sliding and fading|none=At once"},
	{"popups", "over-fullscreen", OPT_BOOL, "true", 0, 0, 0, "Over full-screen windows", "Videos and games", NULL, "Behaviour",
	 "popups.enabled"},
	{"popups", "in-dnd", OPT_BOOL, "false", 0, 0, 0, "All of them in Do Not Disturb",
	 "Otherwise only the ones for keys you press, such as volume", NULL, "Behaviour", "popups.enabled"},

	{"popups", "volume", OPT_BOOL, "true", 0, 0, 0, "Volume", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "microphone", OPT_BOOL, "true", 0, 0, 0, "Microphone on or off", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "output", OPT_BOOL, "true", 0, 0, 0, "Sound output", "Headphones plugged in, another speaker picked", NULL,
	 "Show one for", "popups.enabled"},
	{"popups", "brightness", OPT_BOOL, "true", 0, 0, 0, "Screen brightness", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "keyboard-light", OPT_BOOL, "true", 0, 0, 0, "Keyboard light", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "caps-lock", OPT_BOOL, "true", 0, 0, 0, "Caps Lock", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "num-lock", OPT_BOOL, "true", 0, 0, 0, "Num Lock", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "layout", OPT_BOOL, "true", 0, 0, 0, "Keyboard layout", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "charger", OPT_BOOL, "true", 0, 0, 0, "Charger", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "bluetooth", OPT_BOOL, "true", 0, 0, 0, "Bluetooth devices", NULL, NULL, "Show one for", "popups.enabled"},
	{"popups", "network", OPT_BOOL, "false", 0, 0, 0, "Network", "Connected, disconnected", NULL, "Show one for", "popups.enabled"},
	{"popups", "media", OPT_BOOL, "false", 0, 0, 0, "Next song", NULL, NULL, "Show one for", "popups.enabled"},

	{"popups", "usb", OPT_CHOICE, "full", 0, 0, 0, "USB stick or memory card plugged in", NULL, NULL, "USB sticks", NULL,
	 "full=Notification with Open and Eject|small=Small pop-up|off=Nothing"},
	{"popups", "usb-mount", OPT_BOOL, "true", 0, 0, 0, "Make it ready to use", "Not while the screen is locked", NULL, "USB sticks", NULL},

	{"popups", "usb-open", OPT_BOOL, "false", 0, 0, 0, "Open it by itself", "Nothing on it is ever started", NULL, "USB sticks",
	 "popups.usb-mount"},

	{"popups", "not-responding", OPT_BOOL, "true", 0, 0, 0, "An app isn't responding", "Offers to force it to quit", NULL,
	 "Windows that ask", NULL},
	{"popups", "not-responding-seconds", OPT_INT, "10", 5, 120, 5, "After", "How long it may take to answer first", "s",
	 "Windows that ask", "popups.not-responding"},
	{"popups", "keyring", OPT_BOOL, "true", 0, 0, 0, "lnome's keyring prompt", "Off: GNOME's old one", NULL, "Windows that ask", NULL},
	{"popups", "network-passwords", OPT_BOOL, "true", 0, 0, 0, "Network passwords",
	 "Asks when Wi-Fi, a VPN or mobile internet needs one. Off: nothing asks (from the next login)", NULL, "Windows that ask", NULL},

	// Only the Sound page's slider (sound.c).
	{"sound", "loud", OPT_BOOL, "false", 0, 0, 0, "Louder than 100 %", "The volume slider above goes to 150 %; it can distort",
	 NULL, "Loudness", NULL},
};
// clang-format on

static GPtrArray *added; // const Option*

size_t settings_count(void) {
	return G_N_ELEMENTS(OPTIONS) + (added ? added->len : 0);
}

const Option *settings_option(size_t i) {
	return i < G_N_ELEMENTS(OPTIONS) ? &OPTIONS[i] : g_ptr_array_index(added, i - G_N_ELEMENTS(OPTIONS));
}

void settings_add_option(const Option *o) {
	if (!added)
		added = g_ptr_array_new();
	g_ptr_array_add(added, (gpointer)o);
}

const Page PAGES[] = {
	{"windows", "Windows", "preferences-desktop-appearance-symbolic"},
	{"animations", "Animations", "preferences-desktop-screensaver-symbolic"},
	{"dock", "Dock", "view-app-grid-symbolic"},
	{"multitasking", "Multitasking", "view-grid-symbolic"},
	{"topbar", "Top Bar", "preferences-system-time-symbolic"},
	{"nowplaying", "Now Playing", "audio-x-generic-symbolic"},
	{"popups", "Pop-ups", "preferences-system-notifications-symbolic"},
	{"idle", "Lock & Idle", "system-lock-screen-symbolic"},
	{"recording", "Screen Recording", "media-record-symbolic"},
	{"style", "Bar Style", "applications-graphics-symbolic"},
	{"cursor", "Cursor", "input-mouse-symbolic"},
	{"mouse", "Mouse", "input-mouse-symbolic"},
	{"touchpad", "Touchpad", "input-touchpad-symbolic"},
};
const size_t N_PAGES = G_N_ELEMENTS(PAGES);

const Option *settings_find(const char *group, const char *key) {
	for (size_t i = 0; i < settings_count(); i++) {
		const Option *o = settings_option(i);
		if (!strcmp(o->group, group) && !strcmp(o->key, key))
			return o;
	}
	return NULL;
}

char *settings_dir(void) {
	return g_build_filename(g_get_user_config_dir(), "lnome", NULL);
}

static char *ini_path(void) {
	g_autofree char *dir = settings_dir();
	return g_build_filename(dir, "settings.ini", NULL);
}

// [keyboard] layouts, or the ones config.kdl has (from before there was a page for them).
static char *config_layouts(void) {
	g_autofree char *dir = settings_dir();
	g_autofree char *path = g_build_filename(dir, "config.kdl", NULL);
	g_autofree char *text = NULL;
	if (!g_file_get_contents(path, &text, NULL, NULL))
		return NULL;
	g_autoptr(GRegex) lre = g_regex_new("^\\s*layout\\s+\"([^\"]*)\"", G_REGEX_MULTILINE, 0, NULL);
	g_autoptr(GRegex) vre = g_regex_new("^\\s*variant\\s+\"([^\"]*)\"", G_REGEX_MULTILINE, 0, NULL);
	g_autoptr(GMatchInfo) lm = NULL, vm = NULL;
	if (!g_regex_match(lre, text, 0, &lm))
		return NULL;
	g_autofree char *l = g_match_info_fetch(lm, 1);
	g_autofree char *v = g_regex_match(vre, text, 0, &vm) ? g_match_info_fetch(vm, 1) : NULL;
	g_auto(GStrv) layouts = g_strsplit(l, ",", -1);
	g_auto(GStrv) variants = g_strsplit(v ? v : "", ",", -1);
	guint nv = g_strv_length(variants);
	GString *out = g_string_new(NULL);
	for (guint i = 0; layouts[i]; i++) {
		g_string_append_printf(out, "%s%s", i ? "," : "", g_strstrip(layouts[i]));
		if (i < nv && *g_strstrip(variants[i]))
			g_string_append_printf(out, "+%s", variants[i]);
	}
	return g_string_free(out, FALSE);
}

GKeyFile *settings_load(void) {
	GKeyFile *kf = g_key_file_new();
	g_autofree char *path = ini_path();
	g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
	settings_fill(kf);
	return kf;
}

void settings_fill(GKeyFile *kf) {
	// Fill in defaults and clamp out-of-range values, so every reader sees a complete file.
	for (size_t i = 0; i < settings_count(); i++) {
		const Option *o = settings_option(i);
		g_autofree char *v = g_key_file_get_value(kf, o->group, o->key, NULL);
		if (!v) {
			g_key_file_set_value(kf, o->group, o->key, o->def);
			continue;
		}
		if (o->type == OPT_INT || o->type == OPT_DOUBLE || o->type == OPT_SCALE) {
			double d = g_ascii_strtod(v, NULL);
			if (d < o->min || d > o->max)
				g_key_file_set_value(kf, o->group, o->key, o->def);
		}
		if (o->type == OPT_TIME && !g_regex_match_simple("^([01][0-9]|2[0-3]):[0-5][0-9]$", v, 0, 0))
			g_key_file_set_value(kf, o->group, o->key, o->def);
		if (o->type == OPT_CHOICE) {
			char **ids, **labels;
			settings_choices(o, &ids, &labels);
			if (!g_strv_contains((const char *const *)ids, v))
				g_key_file_set_value(kf, o->group, o->key, o->def);
			g_strfreev(ids);
			g_strfreev(labels);
		}
	}
	if (!g_key_file_has_key(kf, "keyboard", "layouts", NULL)) {
		g_autofree char *layouts = config_layouts();
		if (layouts)
			g_key_file_set_string(kf, "keyboard", "layouts", layouts);
	}
}

void settings_choices(const Option *o, char ***ids, char ***labels) {
	g_autofree char *all = extras_choices(o);
	g_auto(GStrv) items = g_strsplit(all ? all : o->choices ? o->choices : "", "|", -1);
	guint n = g_strv_length(items);
	*ids = g_new0(char *, n + 1);
	*labels = g_new0(char *, n + 1);
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	for (guint i = 0; i < n; i++) {
		char *eq = strchr(items[i], '=');
		(*ids)[i] = eq ? g_strndup(items[i], eq - items[i]) : g_strdup(items[i]);
		const char *label = eq ? eq + 1 : items[i];
		char *shown = strchr(label, '%') ? g_date_time_format(now, label) : NULL;
		if (shown) { // %e pads single-digit days with a space: "Tue  8 Dec"
			char *w = shown;
			for (const char *r = shown; *r; r++)
				if (!(*r == ' ' && (w == shown || w[-1] == ' ')))
					*w++ = *r;
			*w = '\0';
		}
		(*labels)[i] = shown ? g_strstrip(shown) : g_strdup(label);
	}
}

// ---- day and night ---------------------------------------------------------------------------

// What a look is made of: not how much work the wallpaper may be.
static gboolean in_look(const char *group, const char *key) {
	static const char *const cost[] = {"fps", "ascii-fps", "ascii-steadiness", "resolution", "sharp", "hardware-decode",
		"pause-on-battery", "slow-in-saver", "stop-below", NULL};
	return !strcmp(group, "appearance") ? !strcmp(key, "theme") : !strcmp(group, "wallpaper") && !g_strv_contains(cost, key);
}

const char *settings_look(GKeyFile *kf) {
	g_autofree char *now = g_key_file_get_string(kf, "look", "now", NULL);
	return !g_strcmp0(now, "night") ? "night" : "day";
}

// The first night, until something else is picked: what the day has, in warm colours.
static void first_night(GKeyFile *kf) {
	static const char *const warm[][2] = {{"blackhole-color", "ember"}, {"aurora-color", "fire"}, {"nebula-color", "crimson"},
		{"plasma-color", "sunset"}, {"hands-color", "#8a6a52"}, {"meadow-grass", "autumn"}};
	g_key_file_set_string(kf, "appearance", "theme", "ember");
	for (size_t i = 0; i < G_N_ELEMENTS(warm); i++) {
		const Option *o = settings_find("wallpaper", warm[i][0]);
		g_autofree char *choice = g_strdup_printf("%s=", warm[i][1]);
		if (o && (!o->choices || strstr(o->choices, choice)))
			g_key_file_set_string(kf, "wallpaper", warm[i][0], warm[i][1]);
	}
}

gboolean settings_look_set(GKeyFile *kf, const char *look) {
	const char *now = settings_look(kf);
	if (!strcmp(now, look))
		return FALSE;
	static const char *const groups[] = {"appearance", "wallpaper"};
	g_autofree char *away = g_strdup_printf("look %s", now), *back = g_strdup_printf("look %s", look);
	g_key_file_remove_group(kf, away, NULL);
	g_key_file_set_boolean(kf, away, "kept", TRUE); // even if there's nothing else in it
	gboolean known = g_key_file_has_group(kf, back);
	for (size_t g = 0; g < G_N_ELEMENTS(groups); g++) {
		g_auto(GStrv) keys = g_key_file_get_keys(kf, groups[g], NULL, NULL);
		for (char **k = keys; k && *k; k++) {
			if (!in_look(groups[g], *k))
				continue;
			g_autofree char *v = g_key_file_get_value(kf, groups[g], *k, NULL), *as = g_strdup_printf("%s.%s", groups[g], *k);
			g_key_file_set_value(kf, away, as, v);
			if (known)
				g_key_file_remove_key(kf, groups[g], *k, NULL);
		}
	}
	g_auto(GStrv) keys = known ? g_key_file_get_keys(kf, back, NULL, NULL) : NULL;
	for (char **k = keys; k && *k; k++) {
		g_auto(GStrv) at = g_strsplit(*k, ".", 2);
		if (!at[0] || !at[1] || !in_look(at[0], at[1]))
			continue;
		g_autofree char *v = g_key_file_get_value(kf, back, *k, NULL);
		g_key_file_set_value(kf, at[0], at[1], v);
	}
	if (!known && !strcmp(look, "night"))
		first_night(kf);
	g_key_file_remove_group(kf, back, NULL);
	g_key_file_set_string(kf, "look", "now", look);
	settings_fill(kf);
	return TRUE;
}

gboolean settings_get_bool(GKeyFile *kf, const char *group, const char *key) {
	return g_key_file_get_boolean(kf, group, key, NULL);
}

int settings_get_int(GKeyFile *kf, const char *group, const char *key) {
	return g_key_file_get_integer(kf, group, key, NULL);
}

double settings_get_double(GKeyFile *kf, const char *group, const char *key) {
	return g_key_file_get_double(kf, group, key, NULL);
}

char *settings_get_string(GKeyFile *kf, const char *group, const char *key) {
	return g_key_file_get_string(kf, group, key, NULL);
}

static gboolean write_atomically(const char *path, const char *data, GError **err) {
	g_autofree char *dir = g_path_get_dirname(path);
	g_mkdir_with_parents(dir, 0755);
	return g_file_set_contents(path, data, -1, err); // writes a temp file and renames it
}

char *settings_data(GKeyFile *kf) {
	g_key_file_set_comment(kf, NULL, NULL,
		" lnome settings, written by lnome-settings. Read by niri (through settings.kdl),\n"
		" lnome-shell and swayidle. Editing by hand works too.",
		NULL);
	return g_key_file_to_data(kf, NULL, NULL);
}

gboolean settings_save_ini(GKeyFile *kf, GError **err) {
	g_autofree char *path = ini_path();
	g_autofree char *data = settings_data(kf);
	return write_atomically(path, data, err);
}

gboolean settings_save(GKeyFile *kf, GError **err) {
	return settings_save_ini(kf, err) && settings_write_kdl(kf, err);
}

// A colour from the file, checked to be a "#hex" niri understands.
static char *color(GKeyFile *kf, const char *group, const char *key) {
	g_autofree char *c = settings_get_string(kf, group, key);
	size_t n = c ? strlen(c) : 0;
	gboolean ok = n && c[0] == '#' && (n == 4 || n == 5 || n == 7 || n == 9);
	for (size_t i = 1; ok && i < n; i++)
		ok = g_ascii_isxdigit(c[i]);
	return g_strdup(ok ? c : settings_find(group, key)->def);
}

char *settings_layouts(GKeyFile *kf) {
	char *v = g_key_file_get_string(kf, "keyboard", "layouts", NULL);
	if (v && !g_regex_match_simple("^[A-Za-z0-9_-]+(\\+[A-Za-z0-9_-]+)?(,[A-Za-z0-9_-]+(\\+[A-Za-z0-9_-]+)?)*$", v, 0, 0))
		g_clear_pointer(&v, g_free);
	return v;
}

// input { mouse { … } } or touchpad.
static void gen_pointer(GString *s, GKeyFile *kf, const char *group) {
	char num[G_ASCII_DTOSTR_BUF_SIZE];
	gboolean pad = !strcmp(group, "touchpad");
	g_string_append_printf(s, "    %s {\n", group);
	g_ascii_formatd(num, sizeof num, "%.2f", settings_get_int(kf, group, "speed") / 100.0);
	g_string_append_printf(s, "        accel-speed %s\n", num);
	g_autofree char *accel = settings_get_string(kf, group, "accel");
	if (strcmp(accel, "default"))
		g_string_append_printf(s, "        accel-profile \"%s\"\n", accel);
	if (settings_get_bool(kf, group, "natural-scroll"))
		g_string_append(s, "        natural-scroll\n");
	if (settings_get_bool(kf, group, "left-handed"))
		g_string_append(s, "        left-handed\n");
	g_ascii_formatd(num, sizeof num, "%.2f", settings_get_int(kf, group, "scroll-speed") / 100.0);
	g_string_append_printf(s, "        scroll-factor %s\n", num);
	if (!pad) {
		if (settings_get_bool(kf, group, "middle-emulation"))
			g_string_append(s, "        middle-emulation\n");
		if (settings_get_bool(kf, group, "button-scroll"))
			g_string_append(s, "        scroll-method \"on-button-down\"\n        scroll-button 274\n");
	} else {
		g_autofree char *on = settings_get_string(kf, group, "enabled");
		g_autofree char *click = settings_get_string(kf, group, "click");
		g_autofree char *scroll = settings_get_string(kf, group, "scroll");
		if (strcmp(on, "on"))
			g_string_append(s, !strcmp(on, "off") ? "        off\n" : "        disabled-on-external-mouse\n");
		if (settings_get_bool(kf, group, "dwt"))
			g_string_append(s, "        dwt\n");
		if (settings_get_bool(kf, group, "tap")) {
			gboolean drag = settings_get_bool(kf, group, "drag");
			g_string_append_printf(s, "        tap\n        drag %s\n", drag ? "true" : "false");
			if (drag && settings_get_bool(kf, group, "drag-lock"))
				g_string_append(s, "        drag-lock\n");
		}
		if (strcmp(click, "default"))
			g_string_append_printf(s, "        click-method \"%s\"\n", !strcmp(click, "fingers") ? "clickfinger" : "button-areas");
		if (strcmp(scroll, "default"))
			g_string_append_printf(s, "        scroll-method \"%s\"\n", scroll);
	}
	g_string_append(s, "    }\n");
}

static void gen_keyboard(GString *s, GKeyFile *kf) {
	static const char *const XKB[][3] = { // key, choice, xkb option
		{"switch", "alt-shift", "grp:alt_shift_toggle"}, {"switch", "ctrl-shift", "grp:ctrl_shift_toggle"},
		{"switch", "shifts", "grp:shifts_toggle"}, {"caps", "escape", "caps:escape"}, {"caps", "swap", "caps:swapescape"},
		{"caps", "ctrl", "ctrl:nocaps"}, {"caps", "backspace", "caps:backspace"}, {"caps", "none", "caps:none"},
		{"compose", "ralt", "compose:ralt"}, {"compose", "rctrl", "compose:rctrl"}, {"compose", "rwin", "compose:rwin"},
		{"compose", "menu", "compose:menu"},
	};
	g_string_append_printf(s, "    keyboard {\n        repeat-delay %d\n        repeat-rate %d\n        track-layout \"%s\"\n        numlock %s\n",
		settings_get_int(kf, "keyboard", "repeat-delay"), settings_get_int(kf, "keyboard", "repeat-rate"),
		settings_get_bool(kf, "keyboard", "per-window") ? "window" : "global",
		settings_get_bool(kf, "keyboard", "numlock") ? "true" : "false");
	GString *options = g_string_new(NULL);
	for (size_t i = 0; i < G_N_ELEMENTS(XKB); i++) {
		g_autofree char *v = settings_get_string(kf, "keyboard", XKB[i][0]);
		if (!g_strcmp0(v, XKB[i][1]))
			g_string_append_printf(options, "%s%s", options->len ? "," : "", XKB[i][2]);
	}
	// Without layouts niri asks the system (localectl), as long as nothing's set here at all.
	g_autofree char *all = settings_layouts(kf);
	if (all || options->len) {
		g_string_append(s, "        xkb {\n");
		if (all) {
			GString *layouts = g_string_new(NULL), *variants = g_string_new(NULL);
			g_auto(GStrv) list = g_strsplit(all, ",", -1);
			for (guint i = 0; list[i]; i++) {
				char *plus = strchr(list[i], '+');
				if (plus)
					*plus = '\0';
				g_string_append_printf(layouts, "%s%s", i ? "," : "", list[i]);
				g_string_append_printf(variants, "%s%s", i ? "," : "", plus ? plus + 1 : "");
			}
			g_string_append_printf(s, "            layout \"%s\"\n            variant \"%s\"\n", layouts->str, variants->str);
			g_string_free(layouts, TRUE);
			g_string_free(variants, TRUE);
		}
		if (options->len)
			g_string_append_printf(s, "            options \"%s\"\n", options->str);
		g_string_append(s, "        }\n");
	}
	g_string_free(options, TRUE);
	g_string_append(s, "    }\n");
}

// Only what isn't niri's default, so config.kdl can set these too.
static void gen_tiling(GString *s, GKeyFile *kf) { // inside layout
	g_autofree char *width = settings_get_string(kf, "multitasking", "width");
	g_autofree char *center = settings_get_string(kf, "multitasking", "center");
	if (!strcmp(width, "own"))
		g_string_append(s, "    default-column-width {}\n");
	else if (strcmp(width, "default"))
		g_string_append_printf(s, "    default-column-width { proportion %s; }\n",
			!strcmp(width, "third") ? "0.33333" : !strcmp(width, "full") ? "1.0" : "0.66667");
	if (strcmp(center, "never"))
		g_string_append_printf(s, "    center-focused-column \"%s\"\n", center);
	if (settings_get_bool(kf, "multitasking", "center-single"))
		g_string_append(s, "    always-center-single-column\n");
}

static void gen_multitasking(GString *s, GKeyFile *kf) {
	g_autofree char *corner = settings_get_string(kf, "multitasking", "hot-corner");
	if (strcmp(corner, "top-left"))
		g_string_append_printf(s, "\ngestures {\n    hot-corners {\n        %s\n    }\n}\n", corner);

	g_autofree char *scope = settings_get_string(kf, "multitasking", "alt-tab-scope");
	if (!settings_get_bool(kf, "multitasking", "alt-tab")) {
		g_string_append(s, "\nrecent-windows {\n    off\n}\n");
	} else if (strcmp(scope, "all")) {
		g_string_append(s, "\nrecent-windows {\n    binds {\n");
		for (int i = 0; i < 8; i++)
			g_string_append_printf(s, "        %s+%s%s { %s-window scope=\"%s\"%s; }\n", i & 4 ? "Mod" : "Alt", i & 1 ? "Shift+" : "",
				i & 2 ? "grave" : "Tab", i & 1 ? "previous" : "next", scope, i & 2 ? " filter=\"app-id\"" : "");
		g_string_append(s, "    }\n}\n");
	}
}

static void package_include(const char *name, const char *kdl, gpointer s) {
	g_string_append_printf(s, "include optional=true \"settings-%s.kdl\"\n", name);
}

// `v` for between KDL's quotes.
static char *kdl_quoted(const char *v) {
	GString *s = g_string_new(NULL);
	for (; *v; v++) {
		if (*v == '"' || *v == '\\')
			g_string_append_c(s, '\\');
		if ((guchar)*v >= ' ')
			g_string_append_c(s, *v);
	}
	return g_string_free(s, FALSE);
}

// A setting of the desktop GTK reads, or NULL.
static char *system_string(const char *schema, const char *key) {
	GSettingsSchemaSource *src = g_settings_schema_source_get_default();
	g_autoptr(GSettingsSchema) sch = src ? g_settings_schema_source_lookup(src, schema, TRUE) : NULL;
	if (!sch || !g_settings_schema_has_key(sch, key))
		return NULL;
	g_autoptr(GSettings) gs = g_settings_new(schema);
	return g_settings_get_string(gs, key);
}

char *settings_generate_kdl(GKeyFile *kf) {
	GString *s = g_string_new(
		"// Generated by lnome Settings from settings.ini; changes here are overwritten.\n"
		"// config.kdl includes this file at its end, so these values override it.\n\n");
	char num[G_ASCII_DTOSTR_BUF_SIZE];

	g_autofree char *ring = color(kf, "windows", "focus-ring-color");
	if (settings_get_bool(kf, "windows", "focus-ring-theme")) {
		g_autofree char *id = g_key_file_get_string(kf, "appearance", "theme", NULL);
		LnomeTheme t;
		lnome_theme_load(&t, id);
		g_free(ring);
		ring = g_malloc(8);
		lnome_theme_hex(t.accent, ring);
		lnome_theme_clear(&t);
	}
	if (!settings_get_bool(kf, "hotkeys", "at-login"))
		g_string_append(s, "hotkey-overlay {\n    skip-at-startup\n}\n\n");
	g_autofree char *ring_in = color(kf, "windows", "focus-ring-inactive-color");
	g_autofree char *bord = color(kf, "windows", "border-active-color");
	g_autofree char *bord_in = color(kf, "windows", "border-inactive-color");
	g_string_append_printf(s,
		"layout {\n"
		"    gaps %d\n"
		"    focus-ring {\n"
		"        %s\n"
		"        width %d\n"
		"        active-color \"%s\"\n"
		"        inactive-color \"%s\"\n"
		"    }\n"
		"    border {\n"
		"        %s\n"
		"        width %d\n"
		"        active-color \"%s\"\n"
		"        inactive-color \"%s\"\n"
		"    }\n"
		"    shadow {\n"
		"        %s\n"
		"    }\n",
		settings_get_int(kf, "windows", "gaps"),
		settings_get_bool(kf, "windows", "focus-ring") ? "on" : "off",
		settings_get_int(kf, "windows", "focus-ring-width"), ring, ring_in,
		settings_get_bool(kf, "windows", "border") ? "on" : "off",
		settings_get_int(kf, "windows", "border-width"), bord, bord_in,
		settings_get_bool(kf, "windows", "shadows") ? "on" : "off");
	gen_tiling(s, kf);
	g_string_append(s, "}\n\n");

	// The title bar niri draws for programs that can't (Spotify).
	{
		g_autofree char *id = g_key_file_get_string(kf, "appearance", "theme", NULL);
		LnomeTheme t;
		char bg[8], fg[8], b[3][8];
		guint8 btn[3][3];
		lnome_theme_load(&t, id);
		lnome_theme_hex(t.bg, bg);
		lnome_theme_hex(t.fg, fg);
		lnome_theme_button(&t, btn[0], btn[1], btn[2]);
		for (int i = 0; i < 3; i++)
			lnome_theme_hex(btn[i], b[i]);
		g_string_append_printf(s,
			"title-bar {\n    background \"%s\"\n    foreground \"%s\"\n    border \"%s%02x\"\n"
			"    button \"%s\"\n    button-hover \"%s\"\n    button-pressed \"%s\"\n    button-radius %d\n",
			bg, fg, fg, (int)(LNOME_BORDER_ALPHA * 255 + 0.5), b[0], b[1], b[2], lnome_theme_radius(&t));
		lnome_theme_clear(&t);
		// Which buttons and where, and the font: what GTK's header bars go by.
		g_autofree char *layout = system_string("org.gnome.desktop.wm.preferences", "button-layout");
		g_autofree char *font = system_string("org.gnome.desktop.interface", "font-name");
		if (layout) {
			g_autofree char *q = kdl_quoted(layout);
			g_string_append_printf(s, "    layout \"%s\"\n", q);
		}
		if (font) {
			g_autofree char *q = kdl_quoted(font);
			g_string_append_printf(s, "    font \"%s\"\n", q);
		}
		g_string_append(s, "}\n\n");
	}

	int radius = settings_get_int(kf, "windows", "corner-radius");
	gboolean behind = settings_get_bool(kf, "windows", "ring-behind-transparent");
	if (!behind || radius > 0) {
		g_string_append(s, "window-rule {\n");
		if (!behind)
			g_string_append(s, "    // Keep the focus ring and border from filling in behind transparent windows.\n"
							   "    draw-border-with-background false\n");
		if (radius > 0)
			g_string_append_printf(s, "    geometry-corner-radius %d\n    clip-to-geometry true\n", radius);
		g_string_append(s, "}\n\n");
	}

	g_ascii_formatd(num, sizeof num, "%.2f", settings_get_double(kf, "animations", "slowdown"));
	g_string_append_printf(s, "animations {\n    %s\n    slowdown %s\n",
		settings_get_bool(kf, "animations", "enabled") ? "on" : "off", num);
	extras_effect_kdl(kf, s);
	g_string_append(s, "}\n");

	g_string_append(s, "\ninput {\n");
	gen_pointer(s, kf, "mouse");
	gen_pointer(s, kf, "touchpad");
	gen_keyboard(s, kf);
	// (A file may only have one input section.)
	if (settings_get_bool(kf, "windows", "focus-follows-mouse"))
		g_string_append(s, "    focus-follows-mouse max-scroll-amount=\"0%\"\n");
	if (settings_get_bool(kf, "multitasking", "warp"))
		g_string_append(s, "    warp-mouse-to-focus\n");
	if (settings_get_bool(kf, "multitasking", "back-and-forth"))
		g_string_append(s, "    workspace-auto-back-and-forth\n");
	g_string_append(s, "}\n");

	// With no bind, niri suspends.
	g_autofree char *button = settings_get_string(kf, "power", "button");
	g_autoptr(GString) binds = g_string_new(NULL);
	if (strcmp(button, "suspend"))
		g_string_append_printf(binds, "    XF86PowerOff repeat=false allow-inhibiting=false hotkey-overlay-title=null { spawn %s; }\n",
			strcmp(button, "nothing") ? "\"lnome-dialogs\" \"--end-session\" \"power-off\"" : "\"true\"");
	shortcuts_kdl(kf, binds);
	if (binds->len)
		g_string_append_printf(s, "\nbinds {\n%s}\n", binds->str);

	gen_multitasking(s, kf);

	// Only when on: niri builds from before 2026-12-10 don't know these (the config would fail to load).
	gboolean glow = settings_get_bool(kf, "cursor", "glow"), shadow = settings_get_bool(kf, "cursor", "shadow");
	int size = settings_get_int(kf, "cursor", "size");
	if (glow || shadow || size != 24) {
		g_string_append(s, "\ncursor {\n");
		if (size != 24)
			g_string_append_printf(s, "    xcursor-size %d\n", size);
		if (glow) {
			g_autofree char *col = color(kf, "cursor", "glow-color");
			if (settings_get_bool(kf, "cursor", "glow-theme")) {
				g_autofree char *id = g_key_file_get_string(kf, "appearance", "theme", NULL);
				LnomeTheme t;
				lnome_theme_load(&t, id);
				g_free(col);
				col = g_malloc(8);
				lnome_theme_hex(t.accent, col);
				lnome_theme_clear(&t);
			}
			g_ascii_formatd(num, sizeof num, "%.2f", settings_get_int(kf, "cursor", "glow-strength") / 100.0);
			g_string_append_printf(s, "    glow {\n        color \"%s\"\n        radius %d\n        strength %s\n    }\n", col,
				settings_get_int(kf, "cursor", "glow-size"), num);
		}
		if (shadow) {
			g_ascii_formatd(num, sizeof num, "%.2f", settings_get_int(kf, "cursor", "shadow-strength") / 100.0);
			g_string_append_printf(s, "    shadow {\n        offset %d\n        strength %s\n        softness %d\n    }\n",
				settings_get_int(kf, "cursor", "shadow-offset"), num, settings_get_int(kf, "cursor", "shadow-softness"));
		}
		g_string_append(s, "}\n");
	}
	g_string_append(s, "\n");
	pages_kdl(kf, package_include, s);
	return g_string_free(s, FALSE);
}

static gboolean write_kdl(const char *name, const char *kdl, GError **err) {
	g_autofree char *dir = settings_dir();
	g_autofree char *path = g_build_filename(dir, name, NULL);
	// Unchanged: don't touch the file (niri would reload for nothing).
	g_autofree char *old = NULL;
	if (g_file_get_contents(path, &old, NULL, NULL) && !strcmp(old, kdl))
		return TRUE;
	return write_atomically(path, kdl, err);
}

static void write_package(const char *name, const char *kdl, gpointer _) {
	g_autofree char *file = g_strdup_printf("settings-%s.kdl", name);
	g_autofree char *text = g_strconcat("// Generated by lnome Settings from settings.ini; changes here are overwritten.\n", kdl, NULL);
	write_kdl(file, text, NULL);
}

char *settings_try_kdl(GKeyFile *kf, GError **err) {
	pages_kdl(kf, write_package, NULL);
	g_autofree char *kdl = settings_generate_kdl(kf), *dir = settings_dir(), *now = NULL;
	g_autofree char *path = g_build_filename(dir, "settings.kdl", NULL);
	if (g_file_get_contents(path, &now, NULL, NULL) && !strcmp(now, kdl))
		return NULL;
	if (!write_kdl("settings-try.kdl", kdl, err))
		return NULL;
	return g_build_filename(dir, "settings-try.kdl", NULL);
}

gboolean settings_write_kdl(GKeyFile *kf, GError **err) {
	pages_kdl(kf, write_package, NULL); // before what includes them
	g_autofree char *kdl = settings_generate_kdl(kf);
	return write_kdl("settings.kdl", kdl, err);
}

// FHI keeps the theme it uses inside its settings.ini: the [fhi] group holds the theme's keys next to
// FHI's other settings, plus theme=<id>. FHI layers what it finds over its defaults, so the old
// theme's keys go first. Opacity stays FHI's when the theme doesn't set one (as FHI does).
// FHI reads the file when it starts: windows already open keep their look, and save it back when
// something is changed in FHI's own menu.
gboolean settings_sync_fhi(const char *id, const char *theme_path, GError **err) {
	static const char *const keys[] = {"name", "scheme", "window_bg", "window_fg", "panel_bg", "accent", "term_bg",
	                                   "term_fg", "cursor", "palette", "touch", "create", "dest", "remove", "radius",
	                                   "custom_term", NULL};
	g_autofree char *dir = g_build_filename(g_get_user_config_dir(), "fhi", NULL);
	if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
		return TRUE;
	g_autofree char *path = g_build_filename(dir, "settings.ini", NULL);
	g_autoptr(GKeyFile) out = g_key_file_new();
	g_key_file_load_from_file(out, path, G_KEY_FILE_KEEP_COMMENTS, NULL); // none yet: a new one
	g_autoptr(GKeyFile) th = g_key_file_new();
	if (theme_path && !g_key_file_load_from_file(th, theme_path, G_KEY_FILE_NONE, err))
		return FALSE;
	for (const char *const *k = keys; *k; k++) {
		g_key_file_remove_key(out, "fhi", *k, NULL);
		g_autofree char *v = lnome_theme_value(theme_path ? th : NULL, *k);
		if (v && *v)
			g_key_file_set_string(out, "fhi", *k, v);
	}
	g_autofree char *op = lnome_theme_value(theme_path ? th : NULL, "opacity");
	if (op && *op)
		g_key_file_set_string(out, "fhi", "opacity", op);
	g_key_file_set_string(out, "fhi", "theme", id);
	g_autofree char *data = g_key_file_to_data(out, NULL, NULL);
	return g_file_set_contents(path, data, -1, err);
}
