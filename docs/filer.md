# Filer

Filer is the system's file explorer and text editor, `/bin/sos2-filer`, part
of every image. **FILER** in the desktop's dock opens it, or shows it when
it is already open. It is the one program that sees
[the whole file system](#what-it-sees).

## The folder list

The top row shows the folder's path or a message about the last action.
In every folder except the root (`/`), the list starts with `../`, which
opens the parent folder. Folders, marked with a trailing `/`, appear before
files. File sizes below 10,000 bytes appear in bytes, and larger sizes in
KiB or MiB.

Tap a row to choose it, then tap it again to open the folder or edit the file.
Enter or Right opens the chosen row, including `../`. Left or Backspace goes
straight to the parent folder. Up, Down, Page Up, Page Down, Home and End
move the choice. A drag or the mouse wheel scrolls.

| Button         | Key                | Action                                           |
| -------------- | ------------------ | ------------------------------------------------ |
| **NEW FILE**   |                    | Ask for a name and create an empty file          |
| **NEW FOLDER** |                    | Ask for a name and create a folder               |
| **RENAME**     |                    | Ask for the chosen row's new name                |
| **DELETE**     | Delete             | Delete the chosen file or empty folder           |

A name is typed in the bottom row, with the touch keyboard up: **OK** or
Enter takes it, **CANCEL** or Esc leaves things as they were. Names hold up
to 63 printable ASCII characters without `/`, and a whole path up to 127.

**DELETE** asks first: a second **DELETE** right after it removes the file. A
folder has to be empty.

## The editor

Opening a file starts the editor on it. It takes text of up to 32 KiB; a
larger file, or one with NUL bytes in it, stays closed with a message.

- The bottom row shows the file's name and `[modified]`, or a message, then
  the cursor's line and column, **SAVE** and **CLOSE**. Ctrl-S saves and
  Ctrl-Q closes.
- **CLOSE** with unsaved changes asks first: a second **CLOSE** discards
  them.
- A tap puts the cursor where it lands and a drag scrolls. The arrows, Home,
  End, Backspace and Delete work as usual.
- The touch keyboard stays up while the editor is open. Its HIDE key puts it
  away until the next tap on the text.
- A file with CR LF line ends keeps them.

Closing the editor returns to the folder, with the file chosen.

## What it sees

Every other program sees its own [profile](architecture.md#storage) as
`/data` and `/tmp`, and none of the kernel's files. Filer sees all of it:

| Path                        | Contents                                                  |
| --------------------------- | --------------------------------------------------------- |
| `/data`                     | The data volume from its root                             |
| `/data/profiles/browser`    | What web pages see as `/data`                             |
| `/data/profiles/browser/saved` | The browser's saved cookies and web storage (packs and a manifest) |
| `/data/profiles/apps/<id>`  | What the app `<id>` sees as `/data`                       |
| `/data/profiles/updater`    | The updater's `/data`                                     |
| `/data/settings`            | The kernel's Wi-Fi, clock, battery and VNC settings, and a reserve of space for them |
| `/tmp`                      | The temporary volume from its root: `profiles`, as above  |
| `/tmp/profiles/browser/state.sqlite3` | The browser's live cookie and web storage database |
| `/bin`, `/apps`, `/fonts`, `/certs`, `/system`, `/firmware` | The boot files            |

So the script that Rabbit runs as `hello` is
`/data/profiles/apps/rabbit/hello.ra` here. A profile's folder appears once
its program has run.

The boot files are part of the system image and cannot be changed: Filer
says so when asked to. Everything in `/data` and `/tmp` can be changed,
renamed and deleted, the kernel's settings and other programs' files
included. In a RAM session `/data` clears at power-off like `/tmp`.

## Sources

- `programs/filer/filer.c` implements the folder list and
  `programs/filer/edit.c` implements the text editor.
- `sdk/console`: `terminal.c`, the console, keys, pointer and files on
  SOS2's services, which [Rabbit](rabbit.md) shares.
- The kernel gives Filer's process the whole view (`fs_space_init` without a
  profile, `kernel/protection/process.c` and `fs.c`).
