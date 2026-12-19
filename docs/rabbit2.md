# Rabbit2

Rabbit2 (`.ra2`) is SOS2's scripting language and game runtime. Use `rabbit2` in
[Shell](manual.md#shell) for the interactive prompt, or build a standalone dock
app with 2D primitives, immediate-mode 3D (OpenGL ES 3 / animated `.glb`), audio,
input, and packed authored assets.

## The prompt

Enter `rabbit2` in Shell to open the interactive prompt:

```text
rabbit2> var p = vec3(1.0f, 2.0f, 3.0f);
rabbit2> print(p * 2.0f);
vec3(2.0f, 4.0f, 6.0f)
rabbit2> :quit
```

The `rabbit2>` prompt starts a new entry. The `...` prompt means input
continues. Submit with `;` or a blank line.
Press **Up** to recall a whole submission, including continuation lines.
Use the [Shell editing controls](manual.md#shell) to change it and press
**Enter** to run it again. **Down** past the newest entry restores your draft.
`Ctrl-C` discards input or interrupts running code. Type `:quit` or press
`Ctrl-D` to return to Shell. Graphics, 3D, and audio built-ins require building
as an app.

## Building an app

1. In Shell, run `create demo`, then `edit /apps/demo/src/main.ra2`.
2. Optional authored assets (`.glb`, `.png`, `.jpg`, `.ktx2`, `.wav`, `.json`) go in
   `/apps/demo/src/assets/`.
3. Run `build demo`. Shell compiles `main.ra2` and its imports to bytecode,
   packs `src/assets/` into the read-only app image, and links it with
   `/lib/tcc/rabbit2.runtime`.
4. Press **Home** and open **demo** from the dock.

Apps that only call `print()` / `input()` run in terminal mode. Calling `frame()`
(or any 2D/3D built-in) switches to the raw SOS2 display surface. On a runtime
error in graphics mode, the error and stack trace are drawn on screen until a
tap or key press.

Use [`run demo`](manual.md#testing-an-app) in Shell to test the sources
before installation. For example, `run demo "two words"` supplies one line
to `input()`. A test sends `print()` output and any stack trace back to
Shell even after `frame()`. The offscreen run lasts at most three seconds
and starts with an empty, temporary `/data`.

For visual tests, ask the [coding agent](manual.md#coding-agent) to
exercise the controls and compare screenshots before and after input.
Call `frame()` in a loop. Each call after the first presents the previous
frame's drawing and reads new events. A simulated tap or swipe reaches
`pointer()` by default. Calling `touches()` opts into raw touch events
for subsequent gestures.

This app moves a marker to the last press. The position persists
between frames. Use brackets for the pointer map and dots for vectors.

```
func main() {
    var pos = vec2(32f, 32f);
    while true {
        frame();
        var size = screen_size();
        var p = pointer();
        if p["pressed"] && p["y"] >= 0f {
            pos = vec2(p["x"], p["y"]);
        }
        if key_pressed("escape") { return; }
        draw_rect(0f, 0f, size.x, size.y, vec4(0.12f, 0.15f, 0.2f, 1f));
        draw_rect(pos.x, pos.y, 12f, 12f, vec4(1f, 0.8f, 0.3f, 1f));
        draw_text(16f, 8f, "Place a marker", 16f, vec4(1f, 1f, 1f, 1f));
    }
}
```

## Language

- `#` starts a line comment. Simple statements end with `;`.
- Top-level files allow `var`, `func`, and `import "path";` (flat imports without
  aliases; relative `.ra2` paths are resolved from the importing file's folder,
  deduplicated, and imported `main()` is ignored).
- Control flow: `if expr { ... } else if expr { ... } else { ... }`,
  `while expr { ... }`, `for x in list { ... }`, `break;`, `continue;`,
  `return;` / `return expr;`.
- Compound assignment: `+=`, `-=`, `*=`, `/=`.
- Combine conditions with `&&` and `||`. End a statement before its
  comment, as in `var speed = 1f;  # starting speed`.
- Closures: anonymous `func(a, b) { ... }` captures enclosing locals by upvalue
  (including per-iteration `for` loop variables).

### Types (11)

| Type | Examples | Notes |
| --- | --- | --- |
| `nil` | `nil` | Falsy; default return value |
| `bool` | `true`, `false` | Only `false` and `nil` are falsy |
| `int` | `0`, `42`, `-1`, `0xFF00AA` | Signed 32-bit, wrapping `+ - *`, bitwise `& \| ^ ~ << >>`; also used for generational handles |
| `float` | `0f`, `3.14f`, `-0.5f` | 32-bit IEEE 754; mandatory `f` suffix; explicit casts only (`int(x)`, `float(x)`) |
| `vec2`, `vec3`, `vec4` | `vec3(1f, 0f, 0f)` | Immutable inline values; `.x .y .z .w` component reads; `+ - *` component-wise, `* /` with `float`. Colors are `vec4(r, g, b, a)` in `0f..1f`; quaternions are `vec4(x, y, z, w)` |
| `str` | `"hi\n"`, `"\x00"` | Immutable, binary-safe (explicit length) |
| `list` | `[1, "a", nil]` | Growable array; `+` concatenates |
| `map` | `{ "hp": 100 }` | String keys; indexed strictly via `m["hp"]` (no dot sugar) |
| `func` | `func(x) { return x; }` | First-class functions, closures, and built-ins |

## Built-ins

### Core, Collections, Math, JSON, Files & TCP

- **Core:** `type(x)`, `int(x)`, `float(x)`, `str(x)`, `len(x)`, `print(x)`, `input()`, `ticks()`, `sleep(ms)`
- **Lists & Maps:** `list(n, fill)`, `push(a, x)`, `pop(a)`, `remove(a, i)`, `keys(m)`, `has(m, k)`, `del(m, k)`
- **Strings:** `byte(s, i)`, `chr(n)`, `substr(s, start, len)`
- **Math (`float`):** `sin`, `cos`, `tan`, `asin`, `acos`, `atan2`, `sqrt`, `pow`, `abs`, `floor`, `ceil`, `min`, `max`, `clamp`, `lerp`, `rand_seed(i)`, `rand_int(lo, hi)`, `rand_float()`
- **Vectors & Quats:** `vec2`, `vec3`, `vec4`, `dot`, `cross`, `vlen`, `norm`, `dist`, `reflect`, `quat_euler(v3)`, `quat_axis(axis, rad)`, `quat_mul(q1, q2)`, `quat_slerp(q1, q2, t)`, `quat_rotate(q, v3)`
- **JSON & Files:** `json_parse(s)`, `json_encode(v)`, `read_file(path)`, `write_file(path, s)`, `file_exists(path)`, `file_list(dir)`, `file_delete(path)` *(reads check packed `src/assets/` first, then `/data`)*
- **TCP:** `net_open(host, port)`, `net_status(sd)`, `net_send(sd, s)`, `net_recv(sd)`, `net_close(sd)`

### Frame Loop, Input & Audio

- **Frame:** `frame()` presents the previous frame, pumps audio, drains input, pauses while off-screen, and returns `dt` (`float` seconds). `screen_size()` returns `vec2(cols, visible_rows)` in desktop logical pixels (`640..1152 × 432`, or `218` rows above the touch keyboard).
- **Keyboard & Text:** `key_down(k)`, `key_pressed(k)`, `key_released(k)` (Linux scancode `int` or key name `str` like `"w"`, `"space"`, `"left"`, `"esc"`), `input_text()` (US ASCII typed this frame), `keyboard_show(bool)`, `clipboard_get()`, `clipboard_set(s)`, `haptic()`.
- **Pointer, Multitouch & Gamepads:**
  - `pointer()` -> `{ "x", "y", "down", "pressed", "released", "wheel" }`
  - `touches()` -> list of `{ "id", "x", "y", "phase" }` (`"begin"`, `"move"`, `"end"`)
  - `pad_connected(slot)`, `pad_axis(slot, axis)`, `pad_down(slot, btn)`, `pad_pressed(slot, btn)`
- **Audio (48 kHz kernel-mixed streams):** `load_sound(path)` (WAV 8/16-bit PCM or 32-bit float), `sound_from_pcm(samples)` (`list` of `float` `-1f..1f`), `free_sound(id)`, `audio_play(sound_id, vol, loop)`, `audio_stop(stream_id)`, `audio_volume(stream_id, vol)`, `audio_playing(stream_id)`.

### 2D Primitives (7) & Images

Drawing uses logical coordinates. Pass floats for positions, dimensions
and text size, and a `vec4` for color. The pointer is a map, so a
pressed pointer's position is `p["x"]`, `p["y"]` after `var p = pointer();`.
The screen size is a vector, so its components are `size.x` and `size.y`
after `var size = screen_size();`.

Drawn directly onto the native-resolution surface in logical coordinates (composited crisp over 3D):

1. `draw_rect(x, y, w, h, color)`
2. `draw_line(x0, y0, x1, y1, color)`
3. `draw_tri(x0, y0, x1, y1, x2, y2, color)`
4. `draw_image(img, dx, dy, dw, dh, sx, sy, sw, sh, tint)` (`sw == 0f` / `sh == 0f` uses full image; negative flips)
5. `draw_text(x, y, text, size, color)`
6. `text_width(text, size)`
7. `draw_clip(x, y, w, h)` (`draw_clip()` resets)

Images (PNG/JPEG/KTX2 ETC1S): `load_image(path)`, `image_size(img)`, `free_image(img)`.

### Immediate-Mode 3D (`/lib/gles` + Animated `.glb`)

GLES3 initializes lazily on the first 3D call. `scale` (`0.1f..1.0f`) renders 3D to a scaled FBO and blits to the surface so softpipe and mobile GPUs stay smooth while 2D/UI stays full resolution.

- **Pass & Lighting:** `g3d_begin(pos, target, up, fov, scale, clear)`, `g3d_begin_ortho(pos, target, up, ortho_h, scale, clear)`, `g3d_end()`, `g3d_light(dir, color, ambient)`, `g3d_fog(near, far, color)`
- **Matrix Stack:** `g3d_push()`, `g3d_pop()`, `g3d_transform(pos, rot, scale)` (`rot` accepts `vec3` Euler radians or `vec4` quaternion)
- **Procedural Meshes:** `g3d_mesh(positions, normals, uvs, indices)`, `free_mesh(id)`, `mesh_bounds(id)`, `g3d_draw(mesh, tex_or_nil, color)`
- **Models (`.glb` with embedded or external URI textures, node & skeletal animation with automatic >64-bone partitioning, `doubleSided` materials):**
  - `load_model(path)`, `free_model(id)`, `model_set_tex(id, mat_idx, img_or_nil)`
  - `model_anims(id)`, `model_anim_len(id, clip)`, `model_bounds(id)` -> `{ "min": vec3, "max": vec3 }`
  - `model_node_xform(id, clip_or_nil, time, node_name)` -> `{ "pos": vec3, "rot": vec4, "scale": vec3 }`
  - `g3d_draw_model(id, tex_override_or_nil, color)`
  - `g3d_draw_anim(id, clip, time, tex_override_or_nil, color)`
  - `g3d_draw_anim_blend(id, clip_a, time_a, clip_b, time_b, weight, tex_override_or_nil, color)`
- **Projection & Picking:** `g3d_project(world_pos)` -> `vec3(sx, sy, depth)`, `g3d_ray(sx, sy)` -> `{ "origin": vec3, "dir": vec3 }`

## Sources

Rabbit2 lives in `sdk/rabbit2/` (`r2_vm.c`, `r2_compile.c`, `r2_core.c`,
`r2_assets.c`, `r2_platform.c`, `r2_gfx3d.c`) with PNG/JPEG decoding from
`third_party/stb/stb_image.h`. Shell links only the core VM and compiler; built
apps link `/lib/tcc/rabbit2.runtime`.
