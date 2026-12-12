# Rabbit

Rabbit is the SOS2 interpreter for the Rabbit 1.0 language. You can enter
statements at its prompt or run a script. A script is a `.ra` file of
function definitions and imports. Execution starts at `main()`.

## The prompt

Enter `rabbit` in [Shell](manual.md#shell) to open the prompt. Use `print` to display an expression's value: try
`print(2 + 3);` and press Enter. The `...` prompt means input continues.
After a block or function, enter a blank line or append `;` to its closing
brace. Ctrl-C discards what you have typed, for example after an unclosed
bracket or quote.

Prompt variables and function definitions persist. Pass prompt variables to
functions as arguments. A parse error discards the submission. A runtime
error leaves earlier changes in place. Ctrl-C stops running code.

| Command     | Action                                                    |
| ----------- | --------------------------------------------------------- |
| `:list`     | List the scripts                                          |
| `:run name` | Run `name.ra`: load it, call its `main()`, unload it      |
| `:quit`     | Close Rabbit. So do Ctrl-D and a top-level `return expr;` |

`:run` leaves the prompt as it was: the script's functions, and those of the
modules it imports, replace the prompt's only while it runs. To keep a
file's functions at the prompt, `import` it there.

Create a script with `edit double.ra` in Shell. Type `rabbit`, then
`:run double`. The prompt reads the source each time, and file operations
stay within the folder where you started Rabbit. Use `:quit` to return
to Shell. A new prompt starts with fresh variables.

To use the dock, run `new double`, then `cp double.ra /apps/double/src/main.ra`.
Put imported modules in the same folder. Then `build double` packages the
script and its imports with the interpreter. Opening the app runs `main()`
and waits for a key when the script ends. Rebuild to pick up edits.

```text
>>> :list
No scripts yet
>>> :list
double
>>> :run double
2
4
6
```

The second `:list` is after `double.ra`, the script under
[Language](#language), was saved in Shell.

## Language

Newlines count as whitespace. A `#` comment runs to the end of its line.
Names start with a letter or underscore and may also contain digits. End
simple statements with `;`. Use braces around `func`, `while`, `if`, and
optional `else` bodies.

```text
func double(n) {
    return n * 2;
}

func main() {
    var values = [1, 2, 3];
    var i = 0;
    while i < len(values) {
        print(double(values[i]));
        i = i + 1;
    }
}
```

| Type    | Examples              | Behavior                                          |
| ------- | --------------------- | ------------------------------------------------- |
| Integer | `0`, `42`, `-1`       | Signed 32-bit, wrapping arithmetic                |
| Float   | `3.14f`, `10f`        | Single precision, requires the `f` suffix         |
| String  | `"hello"`, `"line\n"` | Immutable. Escapes are `\n`, `\r`, `\"`, and `\\` |
| Boolean | `true`, `false`       | Only `false` and `nil` are falsy                  |
| Nil     | `nil`                 | Also returned when a function reaches its end     |
| Array   | `[]`, `[1, "a", nil]` | Elements may have different types                 |

`var x = value;` declares a local name after evaluating its initializer.
Each block introduces a scope. Inner declarations may shadow outer names.
Declaring the same name twice in one scope is an error. `x = value;` updates
the nearest existing binding. Assignment is a statement.

Define functions at the top level with distinct parameter names. A later
definition replaces an earlier one. Arguments pass by value. An array value
refers to shared storage, so changes to its elements are visible to callers.
Use `return expr;` to return a value.

`import "math";` loads the functions in `math.ra` except `main()`. Relative
imports start in the importing file's directory, or in the current directory
at the prompt. Each module
loads once. Circular imports are errors.

### Operators, highest precedence first

| Operators                 | Meaning                                               |
| ------------------------- | ----------------------------------------------------- |
| `[i]`                     | Zero-based array element or string character code     |
| `!`, unary `-`, unary `+` | Logical negation, numeric negation, numeric identity  |
| `*`, `/`, `%`             | Multiply, divide, integer remainder                   |
| `+`, `-`                  | Add or subtract. `+` also joins strings or arrays     |
| `>`, `>=`, `<`, `<=`      | Numeric or bytewise string comparison                 |
| `==`, `!=`                | Equality by value for strings, by identity for arrays |
| `&&`                      | Logical AND                                           |
| `\|\|`                    | Logical OR                                            |

Arithmetic and ordering require matching types. Division and remainder by
zero are errors. Both logical operators short-circuit and return booleans.

Indexes must be integers in range. For `var grid = [[10, 20], [30, 40]];`,
`grid[1][0]` is `30` and `grid[0][1] = 99;` changes the first row.
`"cat"[1]` is `97`. The constructor `array(n, x)` repeats one value, so
`array(h, array(w, 0))` shares one row. Create each row separately if its
elements should change independently.

## Grammar

A source file is a `program` and a prompt entry is a `submission`. `{ x }`
repeats `x` zero or more times, `[ x ]` makes it optional, and `|` separates
alternatives.

```text
program    = { function | import } ;
submission = { function | import | statement | ";" } ;

function   = "func" name "(" [ name { "," name } ] ")" block ;
import     = "import" string ";" ;
block      = "{" { statement } "}" ;
statement  = "var" name "=" expr ";"
           | target "=" expr ";"
           | "return" expr ";"
           | expr ";"
           | "if" expr block [ "else" block ]
           | "while" expr block ;
target     = name | postfix "[" expr "]" ;

expr       = unary { binary unary } ;
binary     = "*" | "/" | "%" | "+" | "-" | ">" | ">=" | "<" | "<="
           | "==" | "!=" | "&&" | "||" ;
unary      = ( "!" | "-" | "+" ) unary | postfix ;
postfix    = ( call | primary ) { "[" expr "]" } ;
call       = name "(" [ expr { "," expr } ] ")" ;
primary    = integer | float | string | "true" | "false" | "nil"
           | name | "(" expr ")" | "[" [ expr { "," expr } ] "]" ;

name       = ( letter | "_" ) { letter | digit | "_" } ;
integer    = digit { digit } ;
float      = integer [ "." integer ] "f" ;
string     = '"' { character | escape } '"' ;
```

Binary operators group by the precedence table above and associate to the
left. The words `func`, `var`, `if`, `else`, `while`, `return`, `import`,
`true`, `false`, and `nil` are reserved. A string may span lines.

`return` requires a value and `else` requires a block, so write
`return nil;` and `else { if ... }`.

## Built-ins

| Function                          | Result or action                                                                 |
| --------------------------------- | -------------------------------------------------------------------------------- |
| `type(x)`                         | `"int"`, `"float"`, `"string"`, `"bool"`, `"nil"`, or `"array"`                  |
| `int(x)`, `float(x)`, `string(x)` | Explicit type conversion                                                         |
| `array(n, x)`                     | Create an array with `n` entries containing `x`                                  |
| `len(x)`                          | Length of an array or string                                                     |
| `print(x)`                        | Print a value and newline                                                        |
| `input()`                         | Read a line of printable ASCII as a string                                       |
| `load(path)`                      | Read text, or return `nil` on failure                                            |
| `save(path, text)`                | Write text and return `true` on success                                          |
| `clear()`                         | Clear the screen                                                                 |
| `color(fg, bg)`                   | Set foreground and background colors (0–15)                                      |
| `cursor(x, y)`                    | Move the cursor to column `x`, row `y`. Negative coordinates hide it             |
| `write(x, y, c)`                  | Write character code `c` at column `x`, row `y`                                  |
| `console()`                       | Packed console size in cells                                                     |
| `display()`                       | Packed display size in pixels                                                    |
| `fill(x, y, rgb)`                 | Set one pixel to an RGB integer, e.g. `16711680` for red                         |
| `keyboard()`                      | Poll for a key code, or return `nil` if none is ready                            |
| `mouse()`                         | Packed pointer state. A finger on the screen is the left button                  |
| `sleep(ms)`                       | Wait for `ms` milliseconds. Nonpositive durations return immediately             |
| `ticks()`                         | Milliseconds since boot, wrapping after about 24.9 days                          |
| `socket("tcp")`                   | Descriptor or `nil`. There are eight; `socket("udp")` is always `nil`            |
| `connect(sd, "host:port")`        | `true` when connected, `false` while pending, `nil` on failure                   |
| `send(sd, text)`                  | `true` on success, `false` on error. May wait                                    |
| `recv(sd)`                        | Text, `""` if nothing is ready, or `nil` on closure or error                     |
| `close(sd)`                       | `true` when closed, `nil` for no such descriptor                                 |

Read packed values once before decoding.

| Value                | Decode                                            |
| -------------------- | ------------------------------------------------- |
| `var v = console();` | `var cols = v % 4096;`, `var rows = v / 4096;`    |
| `var d = display();` | `var width = d % 4096;`, `var height = d / 4096;` |
| `var m = mouse();`   | `var x = m % 4096;`, `var y = (m / 4096) % 4096;` |

For the mouse, `var buttons = m / 16777216;` extracts the button mask.
Bit 0 means the left button or a finger.

`keyboard()` returns a character's code, 10 for Enter, 8 for Backspace, 27
for Esc, and 128 to 136 for Up, Down, Left, Right, Home, End, Page Up, Page
Down and Delete.

### Networking

`connect` takes an IPv4 address or a host's name before the port. Retry the
same call while its result equals `false`, then send and receive. Close the
descriptor even after a failed or abandoned connection: only `close` frees
it. A send can wait for the peer to accept data. Sending an empty string
on a connected socket succeeds immediately.
Connections are plain TCP, without TLS.

## Limits

Source files, `load`, and `save` allow up to 32 KiB. A prompt submission
holds up to 32,767 bytes, including line breaks between lines. Functions
accept up to eight arguments, string literals hold up to 510 bytes, and
`input()` keeps up to 255 characters. Strings end at the first NUL byte,
including text read from files or sockets. Long array displays are truncated.
A path holds up to 127 characters.

The interpreter collects unused strings and arrays. Recursion and memory are
bounded. Prompt declarations occupy storage until Rabbit closes.

## On SOS2

- **Screen.** The console has 24 rows of 12 by 18 pixel cells, as many
  columns as the screen is wide (67 or 71 on the devices), over a display 432
  pixels high. The touch keyboard covers the lower rows: it comes up while
  the prompt or `input()` waits for typing and while a script polls
  `keyboard()`, and the console then shows the 12 rows around the cursor.
  Its HIDE key puts it away until the next tap on the console.
- **Files.** At the prompt, `load` and `save` use the working folder.
  In a dock app, they start in the app's private `/data`. For `double`,
  Shell sees those files in `/apps/double/data`. Removing the files in
  `/apps/double/bin` keeps the data. The command `delete double` erases the
  entire project. A RAM session loses its files at power-off.
- **Stopping.** Ctrl-C ends a running script with `error line N: stopped`.
  Without a keyboard that has Ctrl, close the app or Shell to end a script that does
  not end itself, which loses the prompt's variables and functions.
- **Network.** TCP only, to host names as well as addresses.
- **Sources.** The interpreter and prompt live in `programs/shell/rabbit.c`.
  Rabbit and Shell use the SDK's
  terminal library (`sdk/terminal/terminal.c`) for the console, the
  keyboard and the pointer; files and sockets are the C library's and
  `<sos2.h>`'s.
