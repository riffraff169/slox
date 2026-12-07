# TextViewer

`lib/textviewer.lox` wraps a GTK `TextView` and its `TextBuffer` in a small
string-oriented API. It is meant for showing text, selecting portions of it,
and getting those portions back as ordinary Lox strings.

```lox
require("textviewer.lox");

Gtk.init();

var viewer = TextViewer("hello world", {"wrap": true});
viewer.select(0, 5);

print viewer.text();             // hello world
print viewer.range(6, 11);       // world
print viewer.selection();        // hello
print viewer.selectionRange();   // [0, 5]
print viewer.length();           // 11
```

Run from the repository root so `lib/` and the native modules are found:

```sh
./bin/slox examples/textviewer.lox
```

`textviewer.lox` loads Gtk once. Reuse the global `Gtk` module for the rest of
the program. Calling `gi.load("Gtk")` a second time currently returns an
invalid wrapper because of a repeat-load cache bug in the GI loader.

## How GTK stores the text

GTK splits the work in two:

- `Gtk.TextView` is the display widget. It owns focus, cursor, and selection.
- `Gtk.TextBuffer` owns the actual text and the iterators used to address it.

A `Gtk.TextView` creates a buffer automatically. `TextViewer` creates one
explicitly and exposes both objects:

```lox
viewer.widget   // the Gtk.TextView
viewer.buffer   // its Gtk.TextBuffer
```

`viewer.widget` is the plain `TextView`, so it can be placed directly in a
`Gtk.ScrolledWindow` or wrapped in any other GTK container.

## Offsets and ranges

Offsets are **character offsets**, not byte offsets. A GTK text iterator points
between characters, so a range is `[start, end)`: it includes `start` and
excludes `end`.

`Gtk.TextBuffer.get_text(start, end, includeHidden)` returns a new Lox
**String**. It is a copy, not a view into the buffer, so the result stays valid
after the buffer changes.

To read the whole buffer, use the start and end iterators:

```lox
var buffer = viewer.buffer;
var all = buffer.get_text(
  buffer.get_start_iter()[1],
  buffer.get_end_iter()[1],
  true
);
```

`TextViewer.text()` does exactly that and is the shorter form.

## Slox `gi` binding quirks

These are easy to miss when using the raw GTK API.

### 1. Out arguments come back as an array

A GI call with out arguments returns:

```lox
[returnValue, out1, out2, ...]
```

`get_start_iter()`, `get_end_iter()`, and `get_iter_at_offset()` have a void
return plus one out iterator, so they actually return:

```lox
[nil, TextIter instance]
```

That is why the examples use `[1]`:

```lox
var start = buffer.get_start_iter()[1];
var end = buffer.get_end_iter()[1];
var iter = buffer.get_iter_at_offset(6)[1];
```

### 2. Selection bounds include the iterators even when false

`get_selection_bounds()` returns three entries:

```lox
[false, startIter, endIter]   // nothing selected
[true,  startIter, endIter]   // selection present
```

Check entry `0` first, then pass `1` and `2` to `get_text()`:

```lox
var bounds = buffer.get_selection_bounds();
if (bounds[0]) {
  print buffer.get_text(bounds[1], bounds[2], true);
}
```

With no selection, `startIter` and `endIter` are equal, so `get_text()` returns
`""` rather than failing.

### 3. Iterators expose character offsets

`TextIter.get_offset()` returns the character offset, which is useful for
turning a GTK selection back into a `[start, end)` pair:

```lox
var bounds = buffer.get_selection_bounds();
if (bounds[0]) {
  print [bounds[1].get_offset(), bounds[2].get_offset()];
}
```

## API

```lox
TextViewer(text, options = nil)
```

| Option | Type | Default | Meaning |
| --- | --- | --- | --- |
| `editable` | Bool | `false` | Allow the user to type in the view. |
| `monospace` | Bool | `true` | Use a monospace font. |
| `wrap` | Bool | `false` | Wrap long lines. |
| `cursorVisible` | Bool | same as `editable` | Show the text cursor. |

Fields:

- `viewer.widget` — the `Gtk.TextView`.
- `viewer.buffer` — the `Gtk.TextBuffer`.
- `viewer.view` — alias for `viewer.widget`.

Methods:

- `viewer.text()` — whole buffer as a String.
- `viewer.range(start, end)` — `[start, end)` as a String.
- `viewer.length()` — character count.
- `viewer.selection()` — selected text, or `""`.
- `viewer.selectionRange()` — `[start, end)` or `nil`.
- `viewer.hasSelection()` — Bool.
- `viewer.select(start, end)` — select a range programmatically.
- `viewer.setText(text)` — replace the whole buffer.
- `viewer.append(text)` — append to the end of the buffer.
- `viewer.setEditable(flag)` — change editability at runtime.

## Example program

`examples/textviewer.lox` creates a window with a scrollable text view and two
buttons: one prints the whole buffer, the other prints the current selection
and its `[start, end)` range.

For a headless smoke test on a machine without a display, GTK4's Broadway
backend works:

```sh
gtk4-broadwayd :20 &
GDK_BACKEND=broadway BROADWAY_DISPLAY=:20 ./bin/slox examples/textviewer.lox
```

The only warning normally seen this way is GTK's benign
`Duplicate call to gdk_frame_timings_submitted()` message.
