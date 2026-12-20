# lnome packages

Optional parts of lnome, each a Debian package of its own (`CMakeLists.txt` builds them):

    cmake -S lnome-packages -B target/lnome-packages -G Ninja && ninja -C target/lnome-packages
    (cd target/lnome-packages && cpack)      # → lnome-<name>_<version>_<arch>.deb

- **Settings pages** (`lnome_package`): a shared library with code, see `lnome-settings/page.h`; `tablet/`.
- **Desktop widgets** (`lnome_widget`): see `lnome-widgets/widget.h`; `widget-clock/`.
- **Looks** (`lnome_look`): plain files, no code that runs in lnome's programs. Described below.

## Looks

A look is a folder `<kind>/<id>/`. The id is the folder's name: `a-z`, `0-9` and `-`, at most 40
characters. lnome finds them in, in this order (the first one with an id wins):

    ~/.config/lnome/<kind>/<id>/        your own
    ~/.local/lnome/share/<kind>/<id>/   lnome installed in your home
    /usr/share/lnome/<kind>/<id>/       packages

Each has an `.ini` file named after its kind (`scene.ini`, `effect.ini`, `shape.ini`, `material.ini`)
with a `name=` in its first group: that's what lnome Settings lists. Installing or removing one takes
effect the next time Settings is opened. Anything that doesn't parse or compile is left out (with a
warning in the journal) and the default is used instead.

### scenes: generated wallpapers

`scenes/<id>/scene.glsl` holds one GLSL ES 1.0 function:

```glsl
vec3 scene(vec2 q)    // q: the pixel, in physical pixels of the screen; returns its colour, 0..1
```

The compositor draws it on the GPU like lnome's own scenes, in every style (Normal, Dithered, ASCII). It can
use `elem_size` (the screen's size in pixels), `scene_time` (seconds, times the speed set in Settings),
`param1` … `param6`, `scene_color()`, and lnome's helpers `hash2`, `vnoise`, `fbm`, `stars`, `hot_ramp`
(see `src/render_helpers/shaders/scaled_surface.frag`). It may not contain `#`, `uniform`, `texture`,
`discard`, `main`, `gl_`, `attribute` or `varying`, and is at most 64 KiB.

`scene.ini`:

```ini
[scene]
name=Lava lamp

[option size]          ; param1 (numbers in their order: param1 … param6)
label=Blob size
min=0.5                ; 0 … 16000
max=2
default=1
step=0.1

[option color]         ; scene_color() (one colour)
type=color
label=Colour
default=#ff6a3d
```

Settings shows these options under the wallpaper when the scene is chosen. Before it is shown,
lnome-wallpaper compiles the scene and times a frame in its own GL context. A scene that doesn't
compile, or that would take the GPU more than 8 ms for a 1080p frame, is not shown.

### effects: window animations

`effects/<id>/effect.ini`, and any of `open.glsl`, `close.glsl`, `minimize.glsl` (a missing one keeps
lnome's own):

```ini
[effect]
name=Genie
minimize-ms=450               ; 50 … 1000
minimize-curve=ease-out-cubic ; linear, ease-out-quad, ease-out-cubic, ease-out-expo
close-ms=180
close-curve=ease-out-quad
```

The shaders are niri's custom animation shaders: `vec4 open_color(vec3 coords_geo, vec3 size_geo)`,
`close_color(…)` and `minimize_color(…)`, with `niri_tex`, `niri_geo_to_tex`, `niri_progress` and
`niri_clamped_progress`. `minimize_color` also gets `niri_target`: the dock icon (x, y, width,
height, where 0..1 is the window). Restoring plays it backwards. They draw anywhere on the screen,
not just over the window.

### shapes: the top bar's pills and the dock

`shapes/<id>/shape.ini`:

```ini
[shape]
name=Hexagon
pill=M 0.5h 0 L w-0.5h 0 L w 0.5h L w-0.5h h L 0.5h h L 0 0.5h Z
dock=…            ; optional, else rounded
menu=…            ; optional outline of the menus, else rounded with menu-radius
menu-radius=6
```

Outlines use the words of an SVG path: `M x y`, `L x y`, `Q cx cy x y`, `C c1x c1y c2x c2y x y`, `Z`.
Each number is a sum of pixels, widths and heights: `12`, `w`, `0.5h`, `w-12`, `0.5w+0.25h-3`.

### materials: what they're made of

`materials/<id>/material.ini`:

```ini
[material]
name=Copper
fill=0 #d99a6c, 55 #a8623c, 100 #6f3a22   ; one colour, or stops (0 … 100) along `angle`
angle=0              ; degrees: 0 = top to bottom, 90 = left to right
sheen=30             ; 0 … 100: lighter towards the top
grain=12             ; 0 … 100: fine speckles
rim=#ffd9bd/50 1     ; lines along the edge: colour, width (px); several, comma-separated
text=#fff6ef         ; text and icons on it (else the theme's)
light=#ffe2c8/55     ; a light that follows the pointer (optional)
light-size=90
texture=paper.png    ; tiled over the fill, at most 1024 × 1024 (optional)
texture-strength=60
```

A colour is `#rrggbb`, or `panel`, `accent`, `text` (the theme's), with `/percent` for how solid it is.
Menus always get enough background behind them to stay readable over windows.

### Making a package of one

Put the folder in this directory under its kind and add a line to `CMakeLists.txt`:

```cmake
lnome_look(scenes lava-lamp SUMMARY "Lava lamp wallpaper for lnome")
```

That gives `lnome-scene-lava-lamp_<version>_all.deb`. To try one without a package, copy the folder
to `~/.config/lnome/<kind>/`.
