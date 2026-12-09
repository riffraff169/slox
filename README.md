clox implementation from https://craftinginterpreters.com

See docs/api_docs.md for class api.

For the X11 + Cairo drawing and plotting library, see docs/canvas.md.

For the GTK text viewer library, see docs/textviewer.md.

For timers, signals, and how blocking native calls keep the event loop alive,
see docs/events.md.

RPM packages split the shared Lox libraries, feature libraries, examples, and
applications into subpackages. Curated applications are installed under
`/usr/share/slox/apps` with prefixed commands: `slox-xxd`, `slox-elf-info`,
`slox-sanitize`, `slox-image-viewer`, `slox-kitty-view`, `slox-plotcalc`,
`slox-playlist-manager`, `slox-mdcat`, and `slox-docgen`. Examples remain in
`/usr/share/slox/examples`.

Several features have been added:
#### `has_method()`
See if a class has a method

#### `operator overloading`

  * `__add__`, `__sub__`, `__mul__`, `__div__`, `__neg__`: Math ops
  * `__lt__`, `__gt__`, `__le__`, `__ge__`, `__eq__`: Comparison
  * `__geti__`, `__seti__`: Index [] and []=

Strings are compared lexicographically by byte value with `<`, `<=`, `>`, and `>=`.

Example:
```
class A { 
 init() { this.a = 1; }
  __add__(a) { this.a = this.a + a.a; return this; }
  to_string() { return "A(${this.a})"; }
}

var a1 = A();
print a1;
var a2 = A();
a2.a = 4;
print a2;
var a3 = a1 + a2;
print a3;
```

#### Lambdas (anonymous functions)
```
var a = [1,2,3,4,5];
print a.each(fun(item) { return item * 3; } );
```

#### Arrays
```
var array = [1, 2, 3, 4, 5];
var a2 = [1; 25]; // fill with 25 1's
var a3 = [1, "fred", [3, 4]]; // mixed types
```

#### Maps
```
var map = {"fred": "father", "barney": "friend" };
```

#### Array ops
push, pop, len, map, dup, isEmpty, select, reduce, join, each, find, slice, sort, reverse, flatten
```
array.select(fun(w) { return w >= 3;} );
```

#### Map ops
keys, values, has, remove, len

#### String ops
trim, contains, toUpper, toLower

#### Math ops
sqrt, abs, floor, ceil, random, pi, exp, hex, oct, bin, `bit_test`, parse, `from_hex`, `from_bin`, round, `to_number`

#### File ops
load, save, exists, list (directory), open, read, readline, write, close, seek, tell, stderr, flush

#### Regex ops
test, match

#### Result type:
```
if (res.ok) { print res.val; } else { print res.err; }
```
or
```
if (res) {
  print res.unwrap();
} else {
  print res.err;
}
```
also
```
var x = res.unwrap_or(default_value);
```

#### Option type:
```
var o = Option([1, 2, 3]);
if (o) print o.unwrap();
var b = Option(nil);
print b.unwrap_or(25);
```
#### GI Module
GObject-Introspection bindings, including GTK4, Gio, and GLib. Methods,
properties, enums, constructors, and signals are discovered from the installed
GIRepository typelibs.

Available helpers:
```
var Gtk = gi.load("Gtk");   // load a namespace; optional second arg is the version
gi.connect(obj, "clicked", fun(sender) { ... });
gi.emit(obj, "activate", nil);
gi.disconnect(obj, handlerId);
gi.loop();                  // run the GLib main loop explicitly
gi.quit();
```

`System.run_backend()` is the general keep-alive: it services timers and
signals and pumps the GI main context when the module is loaded. Call it at the
end of a script instead of writing a `while (true)` loop; `System.stop_backend()`
or `gi.quit()` makes it return.
```

`connect` returns a handler id. Signal callbacks receive the emitter first,
followed by the signal parameters. Signal handlers with a return value should
return the matching Lox value (for example `true`/`false` for key-pressed).
Properties are accessed with their GObject spelling, or with underscores in
place of hyphens. Enum values use their lowercase GIR names, and the uppercase
alias is also available. Introspection functions that report errors raise a
catchable Lox runtime error.
```
import "gi";
var Gdk = gi.load("Gdk");
var Gtk = gi.load("Gtk");
Gtk.init();

var win = Gtk.Window();
win.title = "Lox Layout";
win.default_width = 400;
win.default_height = 300;

var box = Gtk.Box();
box.orientation = Gtk.Orientation.vertical;

var btn = Gtk.Button();
btn.label = "Click Me";

gi.connect(btn, "clicked", fun(sender) {
  print "--- Signal Debug ---";
  print sender;

  var currentLabel = sender.label;
  print "Old Label: " + currentLabel;

  sender.label = "It Works!";
});

gi.connect(win, "close-request", fun(sender) {
  print "Quitting!";
  System.exit(1);
});

box.append(btn);
win.child = box;

print "Window Title is: " + win.title;
win.present();

var controller = Gtk.EventControllerKey();

win.add_controller(controller);

gi.connect(controller, "key-pressed", fun(ctrl, keyval, keycode, state) {
  if ((state & Gdk.ModifierType.control_mask) != 0 and keyval == Gdk.KEY_q) {
    print "Control-Q pressed! Quitting...";
    gi.quit();
    return false;
  }
  print "Key pressed: ", keyval;
  return true;
});

gi.loop();
```
