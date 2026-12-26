# Rabbit2

Rabbit2 (`.ra2`) is SOS2's scripting language for small apps and games. Its
built-in functions draw in 2D and 3D, read keys and touches, play sounds and
use files and TCP. [Shell](manual.md#shell) runs it at a prompt and builds
apps from it.

## The prompt

`rabbit2` in Shell opens it:

```text
rabbit2> var p = vec3(1f, 2f, 3f);
rabbit2> print(p * 2f);
vec3(2.0f, 4.0f, 6.0f)
rabbit2> :quit
```

**Enter** runs an entry that ends in `;` or a blank line and has its
brackets and quotes closed. Until then `...` asks for more. What an entry
defines stays, and can be defined anew. The
[keys are Shell's](manual.md#shell): **Up** brings back a whole entry,
**Ctrl+C** also stops a program, and **Ctrl+D** leaves like `:quit`. The
prompt can use the files in Shell's current folder, but no graphics, keys,
touches or sound: these need an app.

## Building an app

[As for a C app](manual.md#building-and-installing), run `create demo`,
write `/apps/demo/src/main.ra2` and run `build demo`. Shell compiles
`main.ra2` with what it imports and packs the files in `src/assets` and its
folders, without those whose names begin with a dot. `test demo`
[runs it](manual.md#testing-an-app) without installing it.

An app runs its top level, then `main()`, and closes when that returns, after
a key if it has printed since its last `input`. It starts as a terminal, for
`print` and `input`. The first `frame()`, `screen_size()`, drawing or 3D
function turns it into a surface for good. From then on, but for a test,
`print` shows nothing and `input` returns `""`. An error ends the app: its
message and the calls that led to it stay on the screen until a key or, on a
surface, a tap.

This app moves a marker to the last press:

```
func main() {
    var pos = vec2(32f, 32f);
    while !key_pressed("escape") {
        frame();                # show the last drawing, take new input
        var size = screen_size();
        var p = pointer();      # a map, while size and pos are vectors
        if p["pressed"] { pos = vec2(p["x"], p["y"]); }
        draw_rect(0f, 0f, size.x, size.y, vec4(0.12f, 0.15f, 0.2f, 1f));
        draw_rect(pos.x, pos.y, 12f, 12f, vec4(1f, 0.8f, 0.3f, 1f));
        draw_text(16f, 8f, "Place a marker", 16f, vec4(1f, 1f, 1f, 1f));
    }
}
```

## The language

- `#` starts a comment. Simple statements end with `;`, and blocks are
  always in braces.
- A file holds `var`, `func` and `import`, which run from the top down: a
  function may use what stands below it, a `var` only what stands above. All
  files share these names: each is defined once, and none is a built-in
  function's. A variable inside a function can have any name.
- `var speed = 1f;` declares a variable of the block, always with a value. A
  block inside it can have another of the same name.
- `=`, `+=`, `-=`, `*=` and `/=` are statements. They change a variable or
  an item: `a[i] += 1;`.
- `if a { } else if b { } else { }`, `while a { }`, `for x in list { }`,
  `break;`, `continue;` and `return x;`. `for` takes only lists:
  `for k in keys(m) { }`. To count, use `while`.
- `func add(a, b) { return a + b; }` can also stand inside a function, and
  `func(a, b) { }` without a name is a value. Both keep the variables around
  them; a `for` loop has new ones for every item. Inside a function both see
  only what stands above them, and only the one with a name can call itself.
- `import "lib/util";` takes in `lib/util.ra2`, seen from the file that
  imports it and always inside `src`. However often it is imported, it runs
  once. What it defines joins the program, except its `main()`.
- Operators bind as in C. There is no `++`, `%=` or `? :`.

| Type | Examples | |
| --- | --- | --- |
| `nil` | `nil` | What a function without `return` gives, and a map for a missing key |
| `bool` | `true`, `false` | `&&`, `\|\|` and `!` give one. Only `false` and `nil` count as false; `0` and `""` are true. |
| `int` | `42`, `-1`, `0xFF00AA` | 32 bits with a sign, wrapping. `+ - * / %` and `& \| ^ ~ << >>` |
| `float` | `0f`, `3.14f`, `1e-3f` | 32 bits, always written with `f`. `+ - * /` |
| `vec2`, `vec3`, `vec4` | `vec3(1f, 0f, 0f)` | Floats, read as `v.x`, `v.y`, `v.z` and `v.w`; to change one, make a new vector. `+ - *` take two of one kind, component by component; a float multiplies or divides all. A color is `vec4(red, green, blue, alpha)` from `0f` to `1f`, a quaternion `vec4(x, y, z, w)`. |
| `str` | `"hi\n"`, `"\x00"` | Bytes, which cannot be changed. The escapes are `\n \r \t \" \\ \0 \x41`. `s[i]` is a byte as an int, `+` joins. |
| `list` | `[1, "a", nil]` | `a[i]` counts from 0, `+` makes a new list of two. |
| `map` | `{"hp": 100}` | The keys are strings, always in brackets: `m["hp"]`, not `m.hp`. |
| `func` | `func(x) { return x; }` | Built-in functions are values too. |

- Types do not mix: `1 + 2f`, `1 < 2f` and `"n: " + 1` are errors, and
  `1 == 1f` is false. Convert with `int`, `float` and `str`.
- Lists and maps are passed on, not copied, and equal only to themselves.
  Numbers, vectors and strings compare by value.
- An error ends the program and cannot be caught: a wrong type or number of
  arguments, a place outside a list or string, a division by zero, calls
  more than 256 deep.
- All calls that have not returned have room for 4,096 values together:
  their variables, and the items of a list or map as it is written out, a
  pair as two. More ends in the error `value stack overflow`. Build a
  longer list with `+` or `push`, or read it from a file.
- Code can nest about 200 levels, a chain of `else if` aside.

## Built-in functions

There are no others, and each takes exactly the arguments shown. Positions,
sizes, angles in radians and times in seconds are floats, colors `vec4`.
What loads, opens or plays something returns a handle, an int, or `nil` if
it cannot, as `audio_play` and `net_open` in a
[test](manual.md#testing-an-app). Check for it: `nil` in place of a handle
is an error, unless it is allowed below.

### Values

| Function | |
| --- | --- |
| `type(x)`, `len(x)` | The type's name, such as `"vec3"`; the bytes of a string or the items of a list or map |
| `int(x)`, `float(x)` | From a number, a bool or the digits a string begins with: `int("08")` is 8, `int("0x1F")` 31, `int("?")` 0. `int` cuts a fraction off. |
| `str(x)` | The text that `print` shows, of a list or map up to 512 characters. A float's ends in `f`: `str(2.5f)` is `"2.5f"`. For people, `json_encode(2.5f)` gives `"2.5"` and `str(int(2.5f))` `"2"`. |
| `print(x)`, `input()` | Write a value and a new line; read a line, without its end |
| `ticks()`, `sleep(ms)` | Milliseconds since the device started; wait so many. Both are ints. |
| `chr(n)`, `byte(s, i)` | A string of the byte `n`; a byte, as `s[i]` |
| `substr(s, start, length)` | A part of a string, as far as it goes |
| `list(n, x)` | A list of `n` times `x`, 1,000,000 at most. If `x` is a list, all are the same one: make each row of a grid by itself. |
| `push(a, x)`, `pop(a)`, `remove(a, i)` | Add `x` at the end; take out the last item, or item `i`, and return it; without one it is an error |
| `keys(m)`, `has(m, k)`, `del(m, k)` | A list of the keys, in no set order; whether `k` is one; remove it, `false` if it is none |

### Numbers and vectors

| Function | |
| --- | --- |
| `sin(x)`, `cos(x)`, `tan(x)`, `asin(x)`, `acos(x)`, `atan2(y, x)`, `sqrt(x)`, `pow(x, y)`, `floor(x)`, `ceil(x)` | A float from floats |
| `abs(x)`, `min(a, b)`, `max(a, b)`, `clamp(x, low, high)` | All ints or all floats |
| `lerp(a, b, t)` | From `a` at `0f` to `b` at `1f`, two floats or vectors |
| `rand_int(low, high)`, `rand_float()`, `rand_seed(n)` | An int, both ends included; a float from `0f` to below `1f`. Every run has the same numbers until `rand_seed(ticks());`. |
| `vlen(v)`, `norm(v)` | A vector's length; the vector at length 1 |
| `dot(a, b)`, `dist(a, b)`, `cross(a, b)`, `reflect(v, normal)` | Of two vectors of one kind, `cross` of `vec3` |
| `quat_euler(angles)`, `quat_axis(axis, angle)` | A rotation by the angles of a `vec3`, about x, then y, then z; about an axis |
| `quat_mul(a, b)`, `quat_slerp(a, b, t)`, `quat_rotate(q, v)` | `b`, then `a`; from `a` to `b`, as `lerp`; the `vec3` rotated |

### Files, JSON and TCP

Paths start in `/data`, where an app's files stay when it closes; it cannot
make folders there. What reads a file looks in `src/assets` first:
`read_file("maps/1.json")`, `load_image("hero.png")`. A file that the app
writes therefore needs another name than one there.

| Function | |
| --- | --- |
| `read_file(path)`, `write_file(path, s)` | The whole file as a string, or `nil`; whether all of `s` was written |
| `file_exists(path)`, `file_delete(path)` | Whether it is there; whether it was deleted |
| `file_list(folder)` | The names in a folder, such as `"."`, or `nil`; never those in `src/assets` |
| `json_parse(s)`, `json_encode(x)` | The value, with whole numbers as ints and others as floats, or `nil` if `s` is no JSON; a string, with vectors as lists. More than 32 levels are an error. |
| `net_open(host, port)`, `net_close(c)` | A connection, eight at a time, without TLS. No call waits. |
| `net_status(c)` | `"connecting"`, `"connected"` or `"failed"`, and `"closed"` after `net_close`. When the other side ends, it stays `"connected"`: `net_recv` tells. |
| `net_send(c, s)` | How many bytes were taken, up to 4,096: send the rest later. `-1` once it failed |
| `net_recv(c)` | Up to 4,096 bytes, `""` while there are none, `nil` after the other side's end or a failure |

### Frames and input

| Function | |
| --- | --- |
| `frame()` | Show what was drawn, take the input and wait, for up to 60 frames a second. Returns the seconds since the last one, `0.1f` at most. An app that is not on the screen waits here. The surface keeps its picture, so draw over all of it. |
| `screen_size()` | `vec2(columns, rows)` in view: 640 to 1152 by 432, or by 218 above the touch keyboard |
| `pointer()` | The mouse or a finger: a map of the floats `"x"`, `"y"` and `"wheel"`, in steps with up positive, and the bools `"down"`, `"pressed"` and `"released"` |
| `touches()` | A list with a map for each finger: `"x"`, `"y"`, `"id"`, an int, and `"phase"`: `"begin"`, `"move"` or `"end"`; a short tap may show only the last. After the first call fingers come only here, the mouse still to `pointer()`. |
| `key_down(k)`, `key_pressed(k)`, `key_released(k)` | Whether a key is down, or was pressed or let go since the last frame. `k` is the character it types without Shift, `"space"`, `"enter"`, `"tab"`, `"backspace"`, `"delete"`, `"escape"`, `"up"`, `"down"`, `"left"`, `"right"`, `"home"`, `"end"`, `"pgup"`, `"pgdn"`, `"f1"` to `"f12"`, `"shift"`, `"ctrl"` or `"alt"`, of one side `"lshift"`, `"rshift"` and so on, or Linux's number of the key. |
| `input_text()` | The characters typed since the last frame, on a US keyboard, without **Enter**, **Tab** and **Backspace**: ask `key_pressed` for these |
| `keyboard_show(on)`, `haptic()` | Show the touch keyboard for `true`, hide it for `false`; buzz, right after a press |
| `clipboard_get()`, `clipboard_set(s)` | The text, up to 64 KiB, but `""` if it is another program's and **Ctrl+V** was not pressed; whether it was set |

### 2D

Drawing counts in the units of `screen_size()` from the top left, at the
screen's own resolution. An alpha below `1f` lets what is there show
through.

| Function | |
| --- | --- |
| `draw_rect(x, y, w, h, color)`, `draw_tri(x0, y0, x1, y1, x2, y2, color)`, `draw_line(x0, y0, x1, y1, color)` | A line is one pixel of the screen wide. |
| `draw_text(x, y, s, size, color)`, `text_width(s, size)` | Printable ASCII in lines (`\n`) `size` high, with characters about half as wide; the width of the longest line |
| `draw_image(image, x, y, w, h, sx, sy, sw, sh, tint)` | The part at `sx`, `sy` in the image's pixels, stretched to `w` by `h`. `0f` for `sw` or `sh` is the whole side, a negative one mirrors. `tint` multiplies the colors. |
| `draw_clip(x, y, w, h)` | Draw only inside, until `draw_clip()` or the next frame |
| `load_image(path)`, `image_size(image)`, `free_image(image)` | PNG and JPEG up to 8192 pixels a side, KTX2 with ETC1S up to 4096, 256 at a time; the size is a `vec2`. |

### Sound

It goes on while the app keeps calling `frame` or `sleep`.

| Function | |
| --- | --- |
| `load_sound(path)`, `sound_from_pcm(samples)`, `free_sound(sound)` | WAV of 8 or 16 bits or 32-bit floats, mono or stereo, or a list of floats from `-1f` to `1f`, 48,000 a second. Up to five minutes, 128 at a time |
| `audio_play(sound, volume, loop)` | A stream, eight at a time. `volume` is `0f` to `1f`, `loop` a bool. |
| `audio_volume(stream, volume)`, `audio_stop(stream)`, `audio_playing(stream)` | Change it; end it; whether it still plays |

### 3D

OpenGL ES 3 draws between `g3d_begin` and `g3d_end`, which puts the picture
over the whole surface: draw in 2D after it.

```
func main() {
    var tile = g3d_mesh([vec3(-1f, 0f, 1f), vec3(1f, 0f, 1f),
                         vec3(0f, 0f, -1f)], [], [], [0, 1, 2]);
    var origin = vec3(0f, 0f, 0f);
    var angle = 0f;
    while !key_pressed("escape") {
        angle += frame();
        g3d_begin(vec3(0f, 2f, 4f), origin, vec3(0f, 1f, 0f), 60f, 1f,
                  vec4(0f, 0f, 0f, 1f));
        g3d_transform(origin, vec3(0f, angle, 0f), vec3(1f, 1f, 1f));
        g3d_draw(tile, nil, vec4(0.9f, 0.5f, 0.2f, 1f));
        g3d_end();
    }
}
```

| Function | |
| --- | --- |
| `g3d_begin(eye, target, up, fov, scale, clear)`, `g3d_end()` | Look from `eye` at `target`, `fov` degrees from top to bottom, on the color `clear`; the first three are `vec3`. What is 0.1 to 500 away shows. `scale`, `0.1f` to `1f`, is the part of the screen's resolution to draw with: less is faster. |
| `g3d_begin_ortho(eye, target, up, height, scale, clear)` | The same without perspective, for `height` of the world |
| `g3d_light(direction, color, ambient)`, `g3d_fog(near, far, color)` | Light that shines in a direction, and from everywhere; fog that begins at `near` and hides all at `far`, none if that is not farther. They stay until changed. |
| `g3d_transform(position, rotation, scale)` | Move, turn and size what follows, on top of what is set. `rotation` is a quaternion or a `vec3` as for `quat_euler`. |
| `g3d_push()`, `g3d_pop()` | Keep what is set and go back to it, 31 deep. `g3d_begin` starts afresh. |
| `g3d_mesh(positions, normals, uvs, indices)` | A mesh, 256 at a time: lists of `vec3`, `vec3` and `vec2`, and of three ints a triangle, counterclockwise from its front, the only side that shows. Without normals (`[]`) it is lit as if it faced up. An image's top left is at the uv `vec2(0f, 0f)`, its bottom right at `vec2(1f, 1f)`, and beyond it repeats. |
| `g3d_draw(mesh, image, color)`, `mesh_bounds(mesh)`, `free_mesh(mesh)` | `image` can be `nil`; the bounds are `{"min": vec3, "max": vec3}`. |
| `load_model(path)`, `model_bounds(model)`, `free_model(model)` | A `.glb` file, 128 at a time: triangles with their colors, base color textures inside it or beside it, nodes, skins and clips, but no morph targets |
| `model_anims(model)`, `model_anim_len(model, clip)` | The names of its clips; the length of one |
| `g3d_draw_model(model, image, color)` | As it rests. An `image` that is not `nil` replaces its own. |
| `g3d_draw_anim(model, clip, time, image, color)` | At a time of a clip, which repeats |
| `g3d_draw_anim_blend(model, clip_a, time_a, clip_b, time_b, weight, image, color)` | Between two clips: `0f` is `a`, `1f` is `b` |
| `model_set_tex(model, material, image)` | Another image for the material of this number, or with `nil` its own again |
| `model_node_xform(model, clip, time, node)` | Where a named node is in the model, for what a hand holds: `{"pos": vec3, "rot": vec4, "scale": vec3}`, or `nil`. `clip` can be `nil`. |
| `g3d_project(point)` | A point of the world on the screen, `vec3(x, y, depth)`; after `g3d_begin`, each `-1f` if it is behind |
| `g3d_ray(x, y)` | From the screen into the world: `{"origin": vec3, "dir": vec3}` |

An app's values, images and sounds share 48 MiB of memory on 32-bit systems
and 512 MiB on others, with its surface of up to 7 MiB. An image takes 4
bytes a pixel, a second of sound 192,000, an item of a list 20 or 24.
