#!/usr/bin/env python3
"""Exercise the Vala frontend through JIT, native objects, and the shared backend."""
import ctypes
import os
from pathlib import Path
import platform
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CFABRIC = ROOT / "cfabric"

NUMERIC = r"""
int square (int x) { return x * x; }
int dot (int[] a, int[] b) {
    var total = 0;
    for (int i = 0; i < a.length; i++) total += a[i] * b[i];
    return total;
}
int main (string[] args) {
    // Neither a comment containing main( nor an earlier helper is an entry point.
    int[] a = {1, 2, 3};
    int[] b = new int[3];
    b[0] = 4;
    b[1] = 5;
    b[2] = 6;
    var decimal_value = 1.5;
    var sum = 0;
    foreach (var x in a) {
        if (x == 2) continue;
        sum += x;
    }
    stdout.printf ("%d %d %d %d %s\n", square (7), dot (a, b),
                   (int) (decimal_value * 2), sum, args.length > 1 ? args[1] : "none");
    return 0;
}
"""

INHERITANCE = r"""
int mark (int n) {
    print ("%d ", n);
    return n;
}

class DerivedCounter : MiddleCounter {
    public int derived = mark (2);
    public DerivedCounter () { base.named (3); }
    protected int more () { return base.read () + derived; }
    public int result () { return more (); }
    ~DerivedCounter () { mark (6); }
}

class MiddleCounter : ParentCounter {
    public MiddleCounter () { base (0); }
    public MiddleCounter.named (int n) { base (n); }
}

class ParentCounter {
    protected int count = mark (1);
    public ParentCounter (int n) { count += mark (n); }
    protected int read () { return count; }
    ~ParentCounter () { mark (7); }
}

class ImplicitParent {
    public int value;
    public ImplicitParent () { value = 42; }
}

class ImplicitChild : ImplicitParent {}

[Compact]
class CompactParent {
    public int value;
    public CompactParent (int n) { value = n; }
}

[Compact]
class CompactChild : CompactParent {
    public CompactChild () { base (42); }
}

int main () {
    {
        var derived = new DerivedCounter ();
        ParentCounter parent = derived;
        derived = null;
        {
            var other = new DerivedCounter ();
            mark (other.result ());
        }
    }
    print ("\n");
    var child = new ImplicitChild ();
    var compact = new CompactChild ();
    return child.value == compact.value ? 42 : 1;
}
"""

VIRTUAL_METHODS = """
abstract class Calculator {
    protected abstract int scale (int n);
    public virtual int value (int n = 6) { return scale (n); }
}

class FirstCalculator : Calculator {
    protected override int scale (int n) { return n * 6; }
    public override int value (int n) { return base.value (n) + 1; }
}

class SecondCalculator : FirstCalculator {
    public override int value (int n) { return base.value (n) + 5; }
}

int calculate (Calculator calc) { return calc.value (); }
int main () { return calculate (new SecondCalculator ()); }
"""

INTERFACES = """
class RootCounter {}

interface Readable : RootCounter {
    public abstract int read ();
    public virtual int bias () { return 1; }
    public int biased () { return read () + bias (); }
}

interface Doubled : Readable {
    public int twice () { return biased () * 2; }
}

interface Other : RootCounter {
    public abstract int read ();
}

class FirstCounter : RootCounter, Readable, Doubled, Other {
    public virtual int read () { return 18; }
    public override int bias () { return 2; }
    public int Other.read () { return 4; }
}

class SecondCounter : FirstCounter {
    public override int read () { return 17; }
}

int calculate (Doubled doubled, Other other) {
    Readable same = doubled;
    RootCounter root = same;
    return doubled.twice () + other.read ();
}

int main () {
    var instance = new SecondCounter ();
    return calculate (instance, instance);
}
"""

TYPE_CASTS = r"""
class Identity {}
interface Numbered : Identity { public abstract int number (); }
class Present : Identity, Numbered { public int number () { return 42; } }
class Missing : Identity { ~Missing () { print ("disposed\n"); } }

Identity make () { return new Present (); }
Identity miss () { return new Missing (); }

int main () {
    var instance = make ();
    var as_interface = instance as Numbered;
    var as_class = as_interface as Present;
    if (!(instance is Present) || !(instance is Numbered) || instance is Missing) return 1;
    if (as_interface == null || as_class == null || (miss () as Present) != null) return 2;
    Identity empty = null;
    if (empty is Present || (empty as Numbered) != null) return 3;
    return as_class.number ();
}
"""

GOBJECT_CLASSES = r"""
abstract class NativeCounter : GLib.Object {
    protected int value = 5;
    protected string label = "live";
    protected NativeCounter (int n) { value += n; }
    public virtual int count () { return value; }
    ~NativeCounter () { print ("parent:%s %d\n", label, count ()); }
}

class DerivedCounter : NativeCounter {
    public int extra = 12;
    public DerivedCounter () { base (25); }
    public override int count () { return base.count () + extra; }
    ~DerivedCounter () { print ("child:%d\n", extra); }
}

int main () {
    GLib.Object object = new DerivedCounter ();
    var number = object as NativeCounter;
    if (number == null || !(object is DerivedCounter) ||
        !typeof (DerivedCounter).is_a (typeof (NativeCounter))) return 1;
    print ("%s\n", typeof (DerivedCounter).name ());
    return number.count ();
}
"""

GOBJECT_MEMBERS = """
extern int exercise_members (GLib.Object object);

class NativeMembers : GLib.Object {
    public int current_value { get; set; }
    public int seed { get; construct; default = 4; }
    public signal void moved (int amount, string label, double scale, GLib.Object object);
    public NativeMembers (int initial) { Object (seed: initial); }
    public void fire () { moved (7, "vala", 1.5, this); }
}

int main () {
    var instance = new NativeMembers (12);
    int total = 0;
    instance.moved.connect ((amount, label, scale, object) => {
        if (object == instance &&
            ((label == "vala" && scale == 1.5) || (label == "c" && scale == 2.5)))
            total += amount;
    });
    instance.fire ();
    if (total != 7 || exercise_members (instance) != 0) return 1;
    if (total != 42 || instance.current_value != 9 || instance.seed != 12) return 2;
    return 42;
}
"""

GOBJECT_MEMBERS_BRIDGE = """
#include <glib-object.h>

static void notified(GObject *object, GParamSpec *property, gpointer data) {
    (*(int *)data)++;
}

int exercise_members(GObject *object) {
    int notifications = 0;
    gulong handler = g_signal_connect(object, "notify::current-value", G_CALLBACK(notified), &notifications);
    g_object_set(object, "current-value", 9, NULL);
    g_object_set(object, "current-value", 9, NULL);
    g_signal_handler_disconnect(object, handler);
    int value = 0, seed = 0;
    g_object_get(object, "current-value", &value, "seed", &seed, NULL);
    GParamSpec *property = g_object_class_find_property(G_OBJECT_GET_CLASS(object), "seed");
    if (notifications != 1 || value != 9 || seed != 12 || !property ||
        !(property->flags & G_PARAM_CONSTRUCT_ONLY)) return 1;
    g_signal_emit_by_name(object, "moved", 35, "c", 2.5, object);
    return 0;
}
"""

GOBJECT_LAYOUT = """
class NativeBaseLayout : GLib.Object {
    private int hidden = 20;
    protected int state = 21;
    public virtual int count () { return state + hidden; }
}
class NativeDerivedLayout : NativeBaseLayout {
    public int extra = 1;
    public override int count () { return base.count () + extra; }
}
extern int verify_gobject_layout (GLib.Type actual);
int main () { return verify_gobject_layout (typeof (NativeDerivedLayout)); }
"""

GOBJECT_LAYOUT_BRIDGE = """
#include <glib-object.h>

typedef struct {
    GObject parent;
    void *priv;
    gint state;
} NativeBaseLayout;
typedef struct {
    NativeBaseLayout parent;
    void *priv;
    gint extra;
} NativeDerivedLayout;
typedef struct {
    GObjectClass parent;
    gint (*count)(NativeBaseLayout *);
} NativeBaseLayoutClass;

int verify_gobject_layout(GType actual) {
    GTypeQuery query;
    g_type_query(actual, &query);
    if (query.instance_size != sizeof(NativeDerivedLayout) ||
        query.class_size != sizeof(NativeBaseLayoutClass)) return 1;
    NativeDerivedLayout *object = g_object_new(actual, NULL);
    NativeBaseLayoutClass *klass = G_TYPE_INSTANCE_GET_CLASS(object, actual, NativeBaseLayoutClass);
    int result = object->parent.state == 21 && object->extra == 1 && object->parent.priv
        ? klass->count(&object->parent) : 2;
    g_object_unref(object);
    return result;
}
"""

GOBJECT_INTERFACES = """
interface NativeReadable : GLib.Object {
    public abstract int read ();
    public virtual double scale (double value) { return value * 2; }
}

interface NativeReader : NativeReadable {
    public int doubled () { return (int) scale ((double) read ()); }
}

abstract class NativeReaderBase : GLib.Object, NativeReadable, NativeReader {
    public abstract int read ();
    public virtual double scale (double value) { return value; }
}

class NativeReaderDerived : NativeReaderBase {
    public override int read () { return 21; }
    public override double scale (double value) { return base.scale (value) * 2; }
}

int calculate (GLib.Object object) {
    var readable = object as NativeReader;
    if (readable == null || !(object is NativeReadable) ||
        !typeof (NativeReaderDerived).is_a (typeof (NativeReadable))) return 1;
    return readable.doubled ();
}

int main () { return calculate (new NativeReaderDerived ()); }
"""

FUNDAMENTAL_ABI = """
interface EntryReader : EntryBase { public abstract int read (); }
class EntryBase {
    private string label = "live";
    public int number = 21;
    public virtual int read () { return number; }
    ~EntryBase () { print ("%s", label); }
}
class EntryCounter : EntryBase, EntryReader {
    public override int read () { return base.read () * 2; }
}
extern int verify_fundamental (GLib.Type base_type, GLib.Type reader_type, EntryBase value);

int main () {
    EntryBase value = new EntryCounter ();
    var same = value as EntryReader;
    if (same == null || same.read () != 42) return 1;
    return verify_fundamental (typeof (EntryBase), typeof (EntryReader), value);
}
"""

FUNDAMENTAL_BRIDGE = r"""
#include <glib-object.h>
#include <gobject/gvaluecollector.h>

typedef struct {
    GTypeInstance parent;
    gint ref_count;
    void *priv;
    gint number;
} EntryBase;

typedef struct {
    GTypeInterface parent;
    gint (*read)(EntryBase *);
} EntryReaderIface;

int verify_fundamental(GType base_type, GType reader_type, EntryBase *object) {
    if (g_type_fundamental(G_TYPE_FROM_INSTANCE(object)) != base_type ||
        !g_type_check_instance_is_a(&object->parent, reader_type) || object->number != 21)
        return 2;
    EntryReaderIface *iface = g_type_interface_peek(object->parent.g_class, reader_type);
    if (!iface || iface->read(object) != 42) return 3;
    GValue original = G_VALUE_INIT, copy = G_VALUE_INIT;
    g_value_init(&original, base_type);
    g_value_init(&copy, base_type);
    const GTypeValueTable *table = g_type_value_table_peek(base_type);
    GTypeCValue input = {.v_pointer = object};
    if (table->collect_value(&original, 1, &input, 0) != NULL) return 4;
    g_value_copy(&original, &copy);
    g_value_unset(&original);
    gpointer borrowed = NULL;
    GTypeCValue output = {.v_pointer = &borrowed};
    if (table->lcopy_value(&copy, 1, &output, G_VALUE_NOCOPY_CONTENTS) != NULL ||
        borrowed != object || g_value_peek_pointer(&copy) != object) return 5;
    g_value_unset(&copy);
    return 42;
}
"""

INTERFACE_PROPERTIES = """
#if GOBJECT
abstract class PropertyBase : GLib.Object {
#else
abstract class PropertyBase {
#endif
    public abstract int amount { get; set; }
    public virtual int bias { get { return 1; } }
}

interface Measurable : PropertyBase {
    public abstract int amount { get; set; }
    public int doubled { get { return amount * 2; } }
}

class FirstMeasurement : PropertyBase, Measurable {
    public override int amount { get; set; default = 5; }
    public override int bias { get { return base.bias + 1; } }
}

class SecondMeasurement : FirstMeasurement {
    public override int bias { get { return base.bias + 2; } }
}

int main () {
    PropertyBase base_value = new SecondMeasurement ();
    var measure = base_value as Measurable;
    if (measure == null || measure.amount != 5) return 1;
    measure.amount = 19;
    return measure.doubled + base_value.bias;
}
"""

LOCKS = """
class LockFixture : GLib.Object {
    public int count { get; private set; }
    private int steps;
    private static int total;

    public static void add_total () {
        lock (LockFixture.total) total++;
    }

    public void add (LockFixture other) {
        for (int i = 0; i < 4; i++) {
            lock (other.count) {
                other.count++;
                if (i == 0) continue;
                if (i == 1) break;
            }
        }
        lock ((other.count)) {
            lock (other.count) other.count++;
            add_total ();
            return;
        }
    }

    public int value () {
        lock (count);
        var saved = count;
        unlock (count);
        lock (steps) steps++;
        return saved + steps + total;
    }
}

[CCode (has_target = false)]
delegate void LockWorker (LockFixture object);
extern void exercise_lock (LockFixture object, LockWorker worker);

void add (LockFixture object) { object.add (object); }
int main () {
    var instance = new LockFixture ();
    exercise_lock (instance, add);
    return instance.value () == 16001 ? 42 : 1;
}
"""

LOCK_BRIDGE = """
#include <pthread.h>
#include <stdlib.h>

struct LockWork { void *object; void (*worker)(void *); };

static void *run_lock_worker(void *arg) {
    struct LockWork *work = arg;
    for (int i = 0; i < 1000; i++)
        work->worker(work->object);
    return NULL;
}

void exercise_lock(void *object, void (*worker)(void *)) {
    struct LockWork work = { object, worker };
    pthread_t threads[4];
    for (int i = 0; i < 4; i++)
        if (pthread_create(&threads[i], NULL, run_lock_worker, &work)) abort();
    for (int i = 0; i < 4; i++)
        pthread_join(threads[i], NULL);
}
"""

STATIC_MEMBERS = """
namespace Utilities {
    const int Initial = 40;
    class Settings {
        private static int current = Utilities.Initial + 2;
        public static string title = "live";
        public static unowned string label = "fixed";
        public static double ratio = 1.5;
        public static int deferred = calculate ();
        public static int automatic { get; set; default = 6; }
        public static int value {
            get { return current; }
            set { current = value; }
        }
        public static int calculate () { return 7; }
        static construct { current++; }
    }
}

int main () {
    if (Utilities.Settings.value != 42 || Utilities.Settings.title != null ||
        Utilities.Settings.label != "fixed" || Utilities.Settings.deferred != 0 ||
        Utilities.Settings.ratio != 1.5 || Utilities.Settings.automatic != 6) return 1;
    var instance = new Utilities.Settings ();
    var another = new Utilities.Settings ();
    if (instance.value != 43 || another.title != "live" || Utilities.Settings.deferred != 7) return 2;
    instance.value = 36;
    return Utilities.Settings.value + another.automatic;
}
"""

NESTED_TYPES = """
namespace Tools {
    class Outer {
        private const int START = 31;
        private static int extra = 3;
        public int first = 1;
        public Packet create (int number) { return Packet (number); }

        public enum Kind { ADJUST = 4 }
        public delegate int Adjust (int input);
        public struct Packet {
            public int number;
            public Packet (int n) { number = n; }
        }

        public interface Reader : Node { public abstract int read (); }
        public abstract class Node { public abstract int read (); }

        public class Leaf : Node, Reader {
            public class Deep {
                public static int score () { return START + extra; }
            }
            public Leaf.named () {}
            public override int read () {
                var packet = Packet (Deep.score ());
                return packet.number + (int) Kind.ADJUST;
            }
        }

        public int last = 4;
    }

    int measure (Outer.Leaf leaf, Outer.Adjust adjust) {
        Outer.Reader reader = leaf;
        return adjust (reader.read ());
    }
}

int main () {
    var instance = new Tools.Outer.Leaf.named ();
    Tools.Outer.Adjust adjust = (input) => input + 4;
    var outer = new Tools.Outer ();
    Tools.Outer.Packet packet = outer.create (outer.first + outer.last);
    if (packet.number != 5 || Tools.Outer.Leaf.Deep.score () != 34) return 1;
    return Tools.measure (instance, adjust);
}
"""

ACCESSORS = """
class Meter {
    public int count { get; private set; }
    public string text { private get; set; }
    private int backing;
    public int code {
        get { return backing; }
        private set { backing = value; }
    }
    public static int offset { internal get; private set; default = 1; }

    public Meter () {
        count = 10;
        text = "old";
        code = 8;
        offset++;
    }
    public int length () { return text.length; }
}

class Reading {
    public virtual int value { get; protected set; }
}
class AdjustedReading : Reading {
    public override int value { get; set; }
    public void adjust (Reading reading) { reading.value = 7; }
}
class Level {
    public virtual int value { get; set; }
}
class AdjustedLevel : Level {
    protected override int value { get; protected set; }
}

interface Receiver : Reading {
    public abstract int channel { get; set; }
}
class Channel : Reading, Receiver {
    public int channel { get; private set; }
}

int main () {
    var meter = new Meter ();
    meter.text = "updated";
    var reading = new AdjustedReading ();
    reading.adjust (reading);
    var level = new AdjustedLevel ();
    level.value = 8;
    Receiver receiver = new Channel ();
    receiver.channel = level.value;
    return meter.count + meter.length () + meter.code + Meter.offset +
           reading.value + receiver.channel;
}
"""

DYNAMIC_ARRAYS = r"""
int main (string[] args) {
    int[] original = new int[args.length + 2];
    original[1] = 7;
    int[] copied = original;
    copied[1] = 9;
    original = new int[5];
    int[] literal = {1, 2};
    int[] other = literal;
    other[0] = 8;
    return copied[1] == 9 && original[1] == 0 && literal[0] == 1 &&
           original.length == 5 && copied.length == args.length + 2 ? 42 : 1;
}
"""

ARRAY_RESULTS = """
int[] values (int n) {
    int[] a = new int[n];
    a[n - 1] = 37;
    return a;
}
int[] literal () { return {2, 3}; }
int main () {
    var result = values (5);
    return result[4] + literal ()[1] + literal ().length;
}
"""

ARRAY_APPEND = """
int main () {
    int[] a = {1, 2};
    int[] same = a;
    a += 37;
    return a[2] + a.length + same.length;
}
"""

ARRAY_SLICES = """
int main () {
    int[] a = {1, 2, 3, 4};
    var copy = a[:2];
    copy[1] = 15;
    unowned int[] view = a[1:];
    view[0] = 22;
    return copy[1] + a[1] + copy.length + view.length;
}
"""

STRING_FORMAT = r"""
class Message {
    public string text = "start";
}

string format (string prefix, int count) {
    var result = "[%s:%d]".printf (prefix, count);
    return result;
}

void main () {
    string pattern = "%s %.1f %d %%";
    var result = pattern.printf ("units", 2.5f, (int8) (-7));
    string copy = result;
    result = format ("new", 42);
    var message = new Message ();
    message.text = "<%s>".printf (result);
    print ("%s | %s | %s\n", copy, message.text, "100%%".printf ());
    print ("%d %c %d\n", "%05d".printf (7).length,
           "%d".printf (42)[1], (int) ("%s".printf ("ok") == "ok"));
    string[] words = {"a", "b"};
    foreach (var word in words) {
        var formatted = "%s!".printf (word);
        print ("%s\n", formatted);
    }
}
"""

OBJECTS = r"""
public struct Point {
    public int x;
    public int y;
    public Point.diagonal (int i) { x = i; y = i; }
    public void move (int distance) { x += distance; }
    public int sum () { return x + y; }
}
public class Counter {
    private int count = 2;
    public Point position;
    public Counter.at (Point p) { position = p; }
    public void add (int n) { count += n; }
    public int value () { return count + position.sum (); }
}
Counter create (Point p) { return new Counter.at (p); }
void main () {
    var p = Point.diagonal (7);
    var q = p;
    q.move (3);
    var current = create (p);
    var previous = current;
    current = create (q);
    for (int i = 0; i < 4; i++) {
        var alias = previous;
        if (i == 0) continue;
        if (i == 3) break;
        alias.add (1);
    }
    print ("%d %d %d %d\n", p.sum (), q.sum (), current.value (), previous.value ());
}
"""

INLINE_FUNCTIONS = """
extern int getpid ();

inline int evaluate (int n) {
    int total = 0;
    for (int i = 0; i < n; i++) {
        total += i * (getpid () & 7);
    }
    return total;
}

int main () {
    int actual = evaluate (2) + evaluate (3) + evaluate (4) +
                 evaluate (5) + evaluate (6);
    return actual == (getpid () & 7) * 35 ? 42 : 1;
}
"""

OPTIMIZED = """
struct Point {
    public int x;
    public Point (int x) { this.x = x; }
    public void move (int n) { x += n; }
    public int value () { return x; }
}
int main () { var p = Point (40); p.move (2); return p.value (); }
"""

COMPACT = r"""
[Compact]
public class Position {
    public int x;
    public Position (int x) { this.x = x; }
    public int value () { return x; }
}
[Compact (opaque = true)]
class Counter {
    private int count = 2;
    public int value () { return count; }
}
int position_value (Position p) { return p.value (); }
Position create () { return new Position (40); }
int main () {
    var own = create ();
    unowned Position borrow = own;
    var opaque = new Counter ();
    return position_value (borrow) + opaque.value ();
}
"""

DESTRUCTORS = r"""
[Compact]
public class Resource {
    public int n = 7;
    ~Resource () { print ("resource=%d\n", n); }
}
class Owner {
    private Resource resource = new Resource ();
    private int value () { return resource.n; }
    ~Owner () { print ("owner=%d\n", this.value ()); }
}
void main () { var owner = new Owner (); }
"""

PROPERTIES = """
class Counter {
    private int stored = 1;
    public int current {
        get { return stored + 1; }
        set { stored = value * 2; }
    }
    public int automatic { get; set; default = 5; }
}
int main () {
    var c = new Counter ();
    c.current = 18;
    return c.current + c.automatic;
}
"""

DELEGATES = r"""
delegate int Mapper (int n);
int increment (int n) { return n + 1; }
int apply (Mapper map, int n) { return map (n); }
int main () {
    Mapper op = increment;
    int start = apply (op, 10);
    op = (n) => { return n * 2; };
    return apply (op, start) + apply (n => n - 1, 21);
}
"""

CLOSURES = r"""
delegate int Next ();
Next counter (int n) {
    const int STEP = 1;
    Next advance = () => { n += STEP; return n; };
    Next read = () => n;
    advance ();
    if (read () != 39) return () => 1;
    return advance;
}
int invoke (Next next) { return next (); }
int main () {
    Next a = counter (38);
    Next b = a;
    a = () => 1;
    if (invoke (b) != 40) return 2;
    if (invoke (b) != 41) return 3;
    return b ();
}
"""

ENUMS = """
namespace Draw {
    public enum Color { RED = 5, GREEN, BLUE }
    [Flags]
    public enum Mode { READ, WRITE = 8, RUN }
}
Draw.Color pick (Draw.Color c) { return c == Draw.Color.RED ? Draw.Color.BLUE : c; }
int main () {
    const Draw.Mode BOTH = Draw.Mode.WRITE | Draw.Mode.RUN;
    Draw.Mode mode = BOTH & ~Draw.Mode.WRITE;
    Draw.Color[] colors = {Draw.Color.RED, Draw.Color.GREEN};
    return (int) mode + (int) pick (colors[0]) + (int) colors[1];
}
"""

DEFAULTS = """
int delta () { return 7; }
int add (int n, int step = delta ()) { return n + step; }
class Counter {
    private int count;
    public Counter (int initial = 1) { count = initial; }
    public int plus (int step = 2) { return count + step; }
}
int main () {
    var counter = new Counter ();
    return add (30) + counter.plus () + counter.plus (1);
}
"""

SWITCHES = """
enum Color { RED, BLUE }
int select (Color c) {
    switch (c) {
    case Color.RED: return 7;
    default: return 3;
    }
}
int main () {
    int total = 0;
    for (int i = 0; i < 4; i++) {
        switch (i) {
        case 0: continue;
        case 1:
        case 2: total += 10; break;
        default: total += 5; break;
        }
    }
    switch ("%s".printf ("green")) {
    case "green": return total + select (Color.RED) + 10;
    default: return 1;
    }
}
"""

NAMESPACES = """
using App.Tools;
namespace App {
    public const int START = 20;
    namespace Tools {
        public struct Count {
            public int n;
            public Count (int n) { this.n = n; }
        }
        public int base_value () { return START; }
    }
}
namespace App.Tools {
    public const int STEP = 2;
}
int main () {
    App.Tools.Count value = App.Tools.Count (20);
    return base_value () + App.Tools.STEP + value.n;
}
"""

GENERICS = r"""
T identity<T> (T value) { return value; }
namespace Generic {
    public T choose<T,S> (S unused, T value) {
        T copy = identity<T> (value);
        return copy;
    }
}
void main () {
    print ("%d %s\n", Generic.choose<int,double> (1.5, 42), identity<string> ("hello"));
}
"""

BY_REFERENCE = """
struct Point {
    public int n;
    public Point (int n) { this.n = n; }
}
void update (ref Point p, ref int count, out int before) {
    before = p.n;
    p = Point (p.n * 2);
    count++;
}
int main () {
    var p = Point (8);
    int count = 17;
    int before = 0;
    update (ref p, ref count, out before);
    return p.n + count + before;
}
"""

POSIX = r"""
using Posix;

[CCode (cname = "getpid", cheader_filename = "unistd.h")]
extern int system_pid ();

int main () {
    write (STDOUT_FILENO, "posix\n", 6);
    return system_pid () == getpid () ? 0 : 1;
}
"""

GLIB = r"""
int main () {
    GLib.Environment.set_variable ("CFABRIC_VALA_TEST", "ok", true);
    GLib.print ("%s:%d\n", GLib.Environment.get_variable ("CFABRIC_VALA_TEST"),
                (int) (GLib.get_monotonic_time () > 0));
    return 0;
}
"""

GLIB_HASH = r"""
void main () {
    var table = new GLib.HashTable<string,string> (GLib.str_hash, GLib.str_equal);
    table.insert ("first", "value=%d".printf (42));
    var alias = table;
    table = new GLib.HashTable<string,string> (GLib.str_hash, GLib.str_equal);
    unowned string found = alias.lookup ("first");
    var numbers = new GLib.HashTable<int,int> (GLib.direct_hash, GLib.direct_equal);
    numbers.insert (-2, -17);
    print ("%s %d %u %u\n", found, numbers.get (-2), alias.size (), table.size ());
    alias.remove ("first");
}
"""

CONCAT = r"""
void main () {
    string a = "left";
    string b = "right";
    string result = a + (a = b);
    print ("%s %s\n", result, a);
}
"""

MULTILINE = r'''
const string VERBATIM = """first
  second: \n $name "" quoted
#endif
""";
int main () {
    string escaped = "first
second\n";
    return VERBATIM == "first\n  second: \\n $name \"\" quoted\n#endif\n" &&
        escaped == "first\nsecond\n" && """"quoted"""" == "\"quoted\"" &&
        """""" == "" ? 42 : 1;
}
'''

TEMPLATES = r"""
void main () {
    string name = "World";
    int n = 7;
    print ("%s\n", @"Hi $name $(n * (2 + 4)) $(true) 100%!");
}
"""

COALESCE = r"""
string alternate () { print ("made\n"); return "fallback"; }
void main () {
    string? absent = null;
    string present = "present";
    print ("%s %s\n", present ?? alternate (), absent ?? null ?? alternate ());
}
"""

OWNERSHIP_TRANSFER = r"""
[Compact]
public class Number {
    public int n;
    public Number (int n) { this.n = n; }
}
void main () {
    string? source = "%d".printf (42);
    string target = (owned) source;
    var before = new Number (42);
    Number after = (owned) before;
    print ("%s %d %d %d\n", target, (int) (source == null), after.n, (int) (before == null));
}
"""

GLIB_SEQUENCES = r"""
void main () {
    var doubly = new GLib.List<string> ();
    doubly.append ("right");
    doubly.prepend ("left");
    foreach (var item in doubly) print ("%s ", item);
    var singly = new GLib.SList<int> ();
    singly.prepend (3);
    singly.prepend (2);
    int total = 0;
    foreach (var number in singly) total += number;
    var queue = new GLib.Queue<string> ();
    queue.push_tail ("queued");
    var array = new GLib.GenericArray<string> ();
    array.add (queue.pop_head ());
    print ("%d %u ", total, array.length);
    foreach (var value in array) print ("%s", value);
    print ("\n");
}
"""

GEE_COLLECTIONS = r"""
using Gee;
void main () {
    var list = new ArrayList<string> ();
    list.add ("old");
    list[0] = "one";
    var map = new Gee.HashMap<string,int> ();
    map["key"] = 42;
    string first = "";
    foreach (var value in list) first = value;
    print ("%s %d %d %d\n", first, map["key"], list.size, map.size);
}
"""

GLIB_OBJECT_COLLECTIONS = r"""
class CollectionItem : GLib.Object {
    public static int released;
    public int number;
    public CollectionItem (int n) { number = n; }
    ~CollectionItem () { released++; }
}
int main () {
    int total = 0;
    {
        var list = new GLib.List<CollectionItem> ();
        list.append (new CollectionItem (10));
        list.insert (new CollectionItem (12), 0);
        list.reverse ();
        foreach (var item in list) total += item.number;
        var queue = new GLib.Queue<CollectionItem> ();
        queue.push_nth (new CollectionItem (5), 0);
        queue.push_nth (new CollectionItem (7), -1);
        if (queue.length != 2 || new GLib.Queue<CollectionItem> ().length != 0) return 1;
        queue.reverse ();
        CollectionItem item = queue.pop_nth (0);
        if (queue.length != 1) return 2;
        total += item.number + queue.peek_nth (0).number;
        var array = new GLib.GenericArray<CollectionItem?> (2);
        array.add (null);
        array.insert (0, new CollectionItem (8));
        CollectionItem saved = array.steal_index (0);
        total += saved.number;
        array.add (new CollectionItem (100));
        array[1] = saved;
        array.remove_range (0, 2);
        var map = new GLib.HashTable<CollectionItem,CollectionItem> (GLib.direct_hash, GLib.direct_equal);
        map.insert (item, saved);
        {
            GLib.List<unowned CollectionItem> values = map.get_values ();
            foreach (unowned CollectionItem entry in values)
                if (entry.number != 8) return 2;
            foreach (unowned CollectionItem key in map.get_keys ())
                if (key.number != 7) return 3;
        }
        if (map.lookup (item).number != 8 || !map.remove (item)) return 5;
    }
    return CollectionItem.released == 6 ? total : 4;
}
"""

GLIB_GENERIC_SET = r"""
class SetItem : GLib.Object {
    public static int released;
    ~SetItem () { released++; }
}
int main () {
    var names = new GLib.GenericSet<string> (GLib.str_hash, GLib.str_equal, null);
    if (!names.add ("first") || names.add ("first") || !names.contains ("first") || names.length != 1)
        return 1;
    if (!names.remove ("first") || names.length != 0)
        return 2;
    var objects = new GLib.GenericSet<SetItem> (GLib.direct_hash, GLib.direct_equal);
    {
        var item = new SetItem ();
        objects.add (item);
        if (!objects.contains (item) || SetItem.released != 0)
            return 3;
    }
    objects.remove_all ();
    return SetItem.released == 1 && objects.length == 0 ? 42 : 4;
}
"""

GLIB_COMPACT_COLLECTIONS = r"""
int main () {
    var array = new GLib.GenericArray<GLib.Source?> ();
    {
        GLib.Source original = new GLib.IdleSource ();
        original.set_priority (42);
        array.add (null);
        array.add (original);
    }
    GLib.Source saved = array[1];
    array.remove_range (0, 2);
    return saved.get_priority ();
}
"""

GEE_OBJECT_COLLECTIONS = r"""
class CollectionItem : GLib.Object {
    public static int released;
    public int number;
    public CollectionItem (int n) { number = n; }
    ~CollectionItem () { released++; }
}
int main () {
    int total = 0;
    {
        var list = new Gee.ArrayList<CollectionItem> ();
        var map = new Gee.HashMap<string,CollectionItem> ();
        list.insert (0, new CollectionItem (19));
        list.insert (0, new CollectionItem (23));
        CollectionItem first = list.remove_at (0);
        CollectionItem second = list[0];
        if (!list.contains (second) || !list.remove (second)) return 3;
        list.add (new CollectionItem (100));
        list.clear ();
        map["first"] = first;
        map.set ("second", second);
        if (!map.has_key ("first") || !map.has ("second", second)) return 4;
        total = map["first"].number + map.get ("second").number;
        if (!map.unset ("first") || map.has_key ("first")) return 5;
        map.clear ();
    }
    return CollectionItem.released == 3 ? total : 6;
}
"""

GTYPE = r"""
void main () {
    GLib.Type text = typeof (string);
    GLib.Type object_type = typeof (GLib.Object);
    print ("%s %s %d\n", text.name (), object_type.name (), (int) object_type.is_a (object_type));
}
"""

GIO_SIGNAL = r"""
int main (string[] args) {
    var app = new GLib.Application ("org.example.CFabricSignal", GLib.ApplicationFlags.DEFAULT_FLAGS);
    var captured = 42;
    const string STATUS = "captured";
    app.activate.connect (() => {
        GLib.print ("%s=%d\n", STATUS, captured);
        app.quit ();
    });
    return app.run (args);
}
"""

CONDITIONAL = """
#if POSIX && (WITH_BRANCH != false)
int main () { return 7; }
#elif GOBJECT // Default profile.
#if WITH_BRANCH
int main () { return 3; }
#else
int main () { return 5; }
#endif
#else
int main () { return 1; }
#endif
"""

CONSTANTS = r"""
using Settings;

public const int TOTAL = ROWS * COLUMNS;
public const int ROWS = 3;
namespace Settings {
    public const int COLUMNS = 4;
    public class Board {
        private const int FIRST = 1;
        public const int SIZE = TOTAL - 1;
        public int first () { return FIRST; }
    }
}

void main () {
    const string DESCRIPTION = "board" + " size";
    const int OFFSET = 2, INDEX = OFFSET << 1;
    const float FACTOR = 2.5f * 2;
    const bool MATCH = INDEX == 4;
    const int LIMIT = int.MAX;
    if (LIMIT <= 2000000000 || int.MIN >= -2000000000 ||
        uint64.MAX <= uint32.MAX || float.MIN <= 0.0f || double.MAX <= 1.0e300) return;
    int[] cells = new int[Settings.Board.SIZE + OFFSET];
    cells[INDEX] = new Settings.Board ().first ();
    print ("%s=%d first=%d factor=%.1f match=%d\n", DESCRIPTION,
           cells.length, cells[INDEX], FACTOR, (int) MATCH);
}
"""

INTEROP = r"""
public struct Point {
    public int x;
    public int y;
    public Point (int x, int y) { this.x = x; this.y = y; }
    public int sum () { return x + y; }
}
extern void point_shift (ref Point p, int delta, out int before);

int main () {
    var point = Point (10, 4);
    int before = 0;
    point_shift (ref point, 7, out before);
    print ("%d %d\n", before, point.sum ());
    return 0;
}
"""

C_INTEROP = """
struct Point { int x, y; };
void point_shift(struct Point *p, int delta, int *before) {
    *before = p->x + p->y;
    p->x += delta;
}
"""

ABI_ATTRIBUTES = r"""
[Compact]
[CCode (cname = "AuditHandle", lower_case_cprefix = "audit_handle_",
        dup_function = "audit_handle_dup", free_function = "audit_handle_free")]
public extern class Handle {
    public Handle (int value);
    [CCode (instance_pos = -1)]
    public int plus (int delta);
    [ReturnsModifiedPointer]
    public void bump (int delta);
}
[CCode (cname = "audit_before")]
extern int before ([CCode (array_length_pos = 0.9)] int[] values);
[CCode (cname = "audit_without_length")]
extern int without_length ([CCode (array_length = false)] int[] values);
extern int audit_alive ();
[CCode (has_target = false)]
delegate int NativeMapper (int value);
extern int audit_apply (NativeMapper mapper, int value);

int main () {
    int total = 0;
    {
        var first = new Handle (12);
        Handle copy = first;
        first = new Handle (20);
        first.bump (5);
        int[] a = {3, 5};
        total = first.plus (copy.plus (1)) + before (a) + without_length (a);
    }
    return audit_alive () == 0 ? audit_apply ((value) => value * 2, total) : 1;
}
"""

C_ABI_ATTRIBUTES = """
#include <stdlib.h>
struct AuditHandle { int value; };
static int live;
void *audit_handle_new(int value) {
    struct AuditHandle *item = malloc(sizeof(*item));
    item->value = value;
    live++;
    return item;
}
void *audit_handle_dup(const struct AuditHandle *item) {
    return audit_handle_new(item->value);
}
void audit_handle_free(void *item) { free(item); live--; }
int audit_handle_plus(int delta, const struct AuditHandle *item) { return item->value + delta; }
void *audit_handle_bump(struct AuditHandle *item, int delta) {
    int value = item->value;
    audit_handle_free(item);
    return audit_handle_new(value + delta);
}
int audit_before(int count, const int *values) { return count + values[0]; }
int audit_without_length(const int *values) { return values[0] + values[1] + 1; }
int audit_alive(void) { return live; }
int audit_apply(int (*mapper)(int), int value) { return mapper(value); }
"""


def run(*cmd, **kwargs):
    return subprocess.run(cmd, text=True, capture_output=True, timeout=30, **kwargs)


def expect(result, output="", code=0):
    assert (result.returncode, result.stdout) == (code, output), (
        f"{result.args}: rc={result.returncode} stdout={result.stdout!r}\n{result.stderr}"
    )
    assert "[cfabric IR error]" not in result.stderr, result.stderr


def fixture(directory, filename, text):
    path = directory / filename
    path.write_text(text)
    return path


def test_checked_views():
    if platform.machine() not in ("arm64", "aarch64", "x86_64", "AMD64"):
        return
    examples = ROOT / "examples" / "vala"
    views = examples / "checked_views.vala"
    calls = examples / "checked_view_calls.vala"
    results = examples / "checked_borrow_results.vala"
    entries = examples / "checked_collection_entries.vala"
    last_use = examples / "checked_view_last_use.vala"
    hash_entries = examples / "checked_hash_entries.vala"
    profiles = ["posix"]
    if shutil.which("pkg-config") and run("pkg-config", "--exists", "glib-2.0").returncode == 0:
        profiles.append("gobject")
    for profile in profiles:
        for optimized in (True, False):
            env = dict(os.environ)
            if optimized:
                env.pop("CF_NO_OPT", None)
            else:
                env["CF_NO_OPT"] = "1"
            for path in (views, calls, results, entries, last_use):
                expect(run(CFABRIC, f"--profile={profile}", "--checked-views", path, env=env))
            if profile == "gobject":
                expect(run(CFABRIC, "--profile=gobject", "--checked-views", hash_entries, env=env))

    if "gobject" in profiles:
        original = hash_entries.read_text()
        for mutation in ('alias.insert ("key", "other")', 'alias.replace ("key", "other")',
                         'alias.remove ("key")', 'alias.remove_all ()'):
            source = original.replace('if (copy != "before")', f'{mutation};\n    if (copy != "before")')
            rejected = run(CFABRIC, "--profile=gobject", "--checked-views", "--emit-only", "--lang=vala", "-e", source)
            assert rejected.returncode == 1 and "conflicts with a live borrowed HashTable entry" in rejected.stderr, rejected

    view_source, call_source = views.read_text(), calls.read_text()
    for source, diagnostic in (
        (entries.read_text() + """
int check_alias (int[] storage, int[] alias) {
    unowned int[] entry = lookup_entry (storage, 1);
    remove_entry (alias, 1);
    return entry[0];
}
""", "call to 'remove_entry' may write storage with a live unowned view"),
        (results.read_text().replace("value = view[0];", "owner += 7; value = view[0];"),
         "replacement of 'owner' conflicts with a live unowned view"),
        ("unowned int[] bad (int[] src) { int[] local = new int[2]; return local[:]; }",
         "returned view must be borrowed from its array parameter"),
        ("unowned int[] bad (int[] src) { src[0] = 1; return src[:]; }",
         "a borrowed-result function must leave its input read-only"),
        (view_source.replace("total = sum (view);", "owner += 7; total = sum (view);"),
         "replacement of 'owner' conflicts with a live unowned view"),
        (view_source.replace("total = sum (view);", "view[0] = 77; total = sum (view);"),
         "write of 'owner' conflicts with a live unowned view"),
        (call_source.replace("original = first (view);", "update (owner); original = first (view);"),
         "call to 'update' may write storage with a live unowned view"),
        (call_source.replace("original = first (view);", "update (view); original = first (view);"),
         "call to 'update' may write storage with a live unowned view"),
        ("extern void retain_array (int[] values);\n" +
         call_source.replace("update (owner);", "retain_array (owner);"),
         "unknown call effects for 'retain_array'"),
        ("int alias (int[] a, int[] b) { unowned int[] v = a[:]; b[0] = 1; return v[0]; }",
         "write of 'b' conflicts with a live unowned view"),
        (last_use.read_text().replace("if (read) return first (alias);", "if (read) first (alias);")
         .replace("return owner[0];", "return first (alias);"),
         "call to 'update' may write storage with a live unowned view"),
        (last_use.read_text().replace("    while (count > 0) {\n        unowned int[] view = owner[:];",
                                      "    unowned int[] view = owner[:];\n    while (count > 0) {")
         .replace("        owner[0] = 3;\n", ""),
         "replacement of 'owner' conflicts with a live unowned view"),
        ("void bad (int[] owner) { unowned int[] view = owner[:]; view[0] = 1; }",
         "write of 'owner' conflicts with a live unowned view"),
        ("""
int mutate (int[] a) { a[0] = 3; return 0; }
int read (int[] a, int index) { return a[index]; }
int bad (int[] a) {
    unowned int[] view = a[:];
    return read (view, mutate (a));
}
""", "call to 'mutate' may write storage with a live unowned view"),
        ("""
int mutate (int[] a, int[] b) { a[0] = 3; return b[0]; }
int bad (int[] a) {
    unowned int[] view = a[:];
    return mutate (a, view);
}
""", "call to 'mutate' may write storage with a live unowned view"),
        ("""
int mutate (int[] a) { a[0] = 3; return 3; }
unowned int[] bad (int[] a)
    ensures (result[0] == mutate (a))
{
    return a[:];
}
""", "call to 'mutate' may write storage with a live unowned view"),
    ):
        result = run(CFABRIC, "--profile=posix", "--checked-views", "--emit-only", "--lang=vala", "-e", source)
        assert result.returncode == 1 and diagnostic in result.stderr, result
    with tempfile.TemporaryDirectory() as tmp:
        result = run(CFABRIC, "--profile=posix", "--checked-views", "--lang=vala", "-e",
                     view_source.replace("owner[3] == 7", "owner[4] == 7"), cwd=tmp)
        assert result.returncode == -signal.SIGABRT, result


def test_posix_bindings(directory, hosted):
    bindings = directory / "posix-bindings"
    bindings.mkdir()
    fixture(bindings, "posix.vapi", """
        namespace Posix {
            [CCode (cname = "getgid", cheader_filename = "unistd.h")]
            public gid_t fixture_group ();
            [CCode (cname = "SEEK_END", cheader_filename = "stdio.h")]
            public const int FIXTURE_END;
        }
    """)
    bare = """int main () {
        return fixture_group () == %d && FIXTURE_END == Posix.FIXTURE_END ? 42 : 1;
    }""" % os.getgid()
    expect(run(CFABRIC, "--profile=posix", "--vapidir", bindings, "--lang=vala", "-e", bare), code=42)
    qualified = bare.replace("fixture_group ()", "Posix.fixture_group ()").replace(
        "&& FIXTURE_END", "&& Posix.FIXTURE_END")
    expect(run(CFABRIC, "--pkg", "posix", "--vapidir", bindings, "--lang=vala", "-e", qualified), code=42)

    valac = shutil.which("valac")
    if not valac:
        return
    source = fixture(directory, "stock_posix.vala", """
        using Posix;
        const int END = Posix.SEEK_END;
        int main () {
            gid_t gid = getgid ();
            if (gid != Posix.getgid () || geteuid () != Posix.geteuid ()) return 1;
            Posix.errno = 0;
            if (lseek (-1, 0, END) != -1 || Posix.errno != Posix.EBADF) return 2;
            int[] fds = new int[2];
            if (pipe (fds) != 0) return 3;
            if (Posix.close (fds[0]) != 0 || Posix.close (fds[1]) != 0) return 4;
            var dir = opendir (".");
            if (dir == null || dirfd (dir) < 0) return 5;
            var copy = Posix.strdup ("ok");
            return copy == "ok" ? 42 : 6;
        }
    """)
    reference = directory / "stock_posix_reference"
    expect(run(valac, "--profile=posix", "--directory", directory, "-o", reference, source, cwd=directory))
    expect(run(reference), code=42)
    for flags in (("--profile=posix",), ("--pkg=posix",)):
        expect(run(CFABRIC, *flags, source), code=42)
    if hosted:
        executable = directory / "stock_posix"
        expect(run(CFABRIC, "--profile=posix", "-o", executable, source))
        expect(run(executable), code=42)


def test_library():
    name = "libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so"
    lib = ctypes.CDLL(str(ROOT / name))
    for compile_source in (lib.cf_compile, lib.cf_compile_vala):
        compile_source.argtypes = [ctypes.c_char_p]
        compile_source.restype = ctypes.c_int
    lib.cf_get_fn.argtypes = [ctypes.c_char_p]
    lib.cf_get_fn.restype = ctypes.c_void_p
    lib.cf_last_error.restype = ctypes.c_char_p
    lib.cf_compile_vala_with_profile.argtypes = [ctypes.c_char_p, ctypes.c_int]
    lib.cf_compile_vala_with_profile.restype = ctypes.c_int

    assert lib.cf_compile_vala(b"int broken () { return ; }") == -1
    assert b"Vala:" in lib.cf_last_error()
    assert lib.cf_compile_vala(b"public int square (int n) { return n * n; }") == 0
    square = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(lib.cf_get_fn(b"square"))
    assert square(-7) == 49
    profile_source = b"int pid () { return getpid (); }"
    assert lib.cf_compile_vala_with_profile(profile_source, 1) == 0
    pid = ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"pid"))
    assert pid() == os.getpid()
    assert lib.cf_compile_vala(profile_source) == -1
    assert b"unknown function 'getpid'" in lib.cf_last_error()
    if shutil.which("valac"):
        source = b"uint group_id () { return getgid (); }"
        assert lib.cf_compile_vala_with_profile(source, 1) == 0, lib.cf_last_error()
        group_id = ctypes.CFUNCTYPE(ctypes.c_uint)(lib.cf_get_fn(b"group_id"))
        assert group_id() == os.getgid()
        assert lib.cf_compile_vala(source) == -1
    if lib.cf_compile(b"int twice(int x) { return x * 2; }") == 0:
        twice = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int)(lib.cf_get_fn(b"twice"))
        assert twice(21) == 42
        assert lib.cf_compile_vala(b"int answer () { return 42; }") == 0
        assert twice(20) == 40
    else:
        assert b"disabled at build time" in lib.cf_last_error()
    assert square(-5) == 25
    if shutil.which("pkg-config") and run("pkg-config", "--exists", "gobject-2.0").returncode == 0:
        source = b"""
            class JitCounter {
                private string label = "four";
                public virtual int count () { return NUMBER + label.length; }
            }
            int count () { return new JitCounter ().count (); }
        """
        assert lib.cf_compile_vala(source.replace(b"NUMBER", b"38")) == 0, lib.cf_last_error()
        first = ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"count"))
        assert first() == 42
        assert lib.cf_compile_vala(source.replace(b"NUMBER", b"39").replace(b'"four"', b'"abc"')) == 0
        second = ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"count"))
        assert first() == 42 and second() == 42
        lib.cf_reset_globals()
        assert second() == 42 and first() == 42


def test_assertions(directory, hosted):
    source = fixture(directory, "assertions.vala", """
        bool advance (ref int n) { n++; return n == 42; }
        int main () {
            int n = 41;
            assert (advance (ref n));
            assert (n == 42);
            return n;
        }
    """)
    failure = fixture(directory, "failed_assertion.vala", """
        void verify (int n) {
            assert (n == 42);
        }
        void main () { verify (0); }
    """)
    def expect_failure(result, expression):
        assert result.returncode == -signal.SIGABRT and expression in result.stderr, (
            f"{result.args}: rc={result.returncode}\n{result.stderr}"
        )

    glib = shutil.which("pkg-config") and run("pkg-config", "--exists", "glib-2.0").returncode == 0
    for profile in (("posix", "gobject") if glib else ("posix",)):
        args = (CFABRIC, f"--profile={profile}")
        expect(run(*args, source), code=42)
        expect_failure(run(*args, failure), "n == 42")
        if hosted:
            exe = directory / "assertions"
            expect(run(*args, "-o", exe, failure))
            expect_failure(run(exe), "n == 42")
    if glib:
        terminal = fixture(directory, "assert_not_reached.vala", """
            int choose (bool valid) {
                if (valid) return 42;
                GLib.assert_not_reached ();
            }
            int main (string[] args) {
                GLib.assert (true);
                return choose (args.length == 1);
            }
        """)
        expect(run(CFABRIC, "--pkg", "glib-2.0", terminal), code=42)
        expect_failure(run(CFABRIC, "--pkg", "glib-2.0", terminal, "--", "fail"),
                       "code should not be reached")
    invalid = run(CFABRIC, "--profile=posix", "--lang=vala", "--emit-only", "-e",
                  "void main () { assert (1); }")
    assert invalid.returncode == 1 and "condition must be bool" in invalid.stderr, invalid.stderr


def test_namespace_fields(directory, hosted):
    declarations = fixture(directory, "namespace_fields.vala", """
        int file_counter = 18;
        namespace Shared {
            public struct DataPair {
                public int value;
                public unowned string name;
            }
            public DataPair numbers = { 19, "hello" };
            public string? saved;
            private int hidden = 1;
            public int finish (int value) { return value + hidden + file_counter; }
            namespace Tools {
                public struct Answer { public int value; }
                public int value (Answer answer) { return answer.value; }
            }
        }
    """)
    consumer = fixture(directory, "namespace_consumer.vala", """
        using Shared;
        void increase (ref int value) { value++; }
        int main () {
            saved = "old";
            Shared.saved = numbers.name;
            increase (ref Shared.numbers.value);
            file_counter++;
            Tools.Answer answer = Tools.Answer ();
            answer.value = finish (numbers.value + 2);
            return saved == "hello" && Shared.hidden == 1 ? Tools.value (answer) : 1;
        }
    """)
    args = (CFABRIC, "--profile=posix")
    for sources in ((declarations, consumer), (consumer, declarations)):
        expect(run(*args, *sources), code=42)
    if hosted:
        executable = directory / "namespace_exe"
        expect(run(*args, "-o", executable, consumer, declarations))
        expect(run(executable), code=42)
        valac = shutil.which("valac")
        if valac:
            expect(run(valac, "--profile=posix", "-o", executable, consumer, declarations, cwd=directory))
            expect(run(executable), code=42)
        bridge = fixture(directory, "namespace_fields.c", """
            extern int file_counter;
            int advance_counter(void) { return ++file_counter; }
        """)
        native = fixture(directory, "namespace_native.vala", """
            extern int advance_counter ();
            int file_counter = 41;
            int main () { advance_counter (); return file_counter; }
        """)
        obj = directory / "namespace_fields.o"
        expect(run("cc", "-c", "-o", obj, bridge))
        expect(run(*args, "-o", executable, native, obj))
        expect(run(executable), code=42)
    for code, diagnostic in (
        ("int make () { return 1; } int n = make ();", "expected a constant expression"),
        ('string value = "text";', "owned namespace fields"),
        ("int value; int value () { return 1; }", "duplicate namespace declaration"),
    ):
        rejected = run(*args, "--lang=vala", "--emit-only", "-e", code)
        assert rejected.returncode == 1 and diagnostic in rejected.stderr, rejected.stderr


def test_main_blocks(directory, hosted):
    helper = fixture(directory, "main_block_helper.vala", """
        namespace Demo {
            public void increase (ref int value) { value++; }
        }
    """)
    source = fixture(directory, "main_block.vala", """
        using Demo;
        int initial = 40;
        var value = initial;
        {
            int increment = 2;
            for (int i = 0; i < increment; i++) increase (ref value);
        }
        print ("%d\n", value);
    """)
    cases = [(("--profile=posix",), (source, helper), "42\n")]
    pkg_config = shutil.which("pkg-config")
    if pkg_config and run(pkg_config, "--exists", "gio-2.0").returncode == 0:
        asynchronous = fixture(directory, "async_main_block.vala", """
            async int compute () { return 42; }
            int value = 0;
            value = 1;
            GLib.Idle.add (main.callback);
            yield;
            var answer = yield compute ();
            print ("%d\n", answer + value - 1);
        """)
        cases.append((("--pkg", "gio-2.0"), (asynchronous,), "42\n"))
    for flags, files, output in cases:
        expect(run(CFABRIC, *flags, *files), output)
        if hosted:
            executable = directory / "main_block_exe"
            expect(run(CFABRIC, *flags, "-o", executable, *files))
            expect(run(executable), output)
            valac = shutil.which("valac")
            if valac:
                expect(run(valac, "--disable-warnings", *flags, "-o", executable, *files, cwd=directory))
                expect(run(executable), output)
    another = fixture(directory, "other_main_block.vala", 'print ("duplicate");')
    duplicate = run(CFABRIC, "--profile=posix", "--emit-only", source, helper, another)
    assert duplicate.returncode == 1 and "multiple entry points" in duplicate.stderr, duplicate.stderr
    invalid = run(CFABRIC, "--profile=posix", "--lang=vala", "--emit-only", "-e", "return 42;")
    assert invalid.returncode == 1 and "incompatible types" in invalid.stderr, invalid.stderr


def test_source_semantics(directory, hosted):
    helper = fixture(directory, "shared_helper.vala", """
        namespace Fixture.Math {
            public const int Offset = 1;
            public class Counter : Middle {
                public int value;
                public Counter (int n) { value = n; }
                public int read () {
                    Measurement measurement;
                    measurement = Measurement ();
                    measurement.value = value;
                    return measurement.value + adjustment ();
                }
            }
            public int twice (int n) { return n * 2; }
        }
        namespace Fixture {
            using Math;
            int read (int n) { return twice (n) + Math.Offset; }
        }
    """)
    entry = fixture(directory, "shared_entry.vala", """
        using Fixture.Math;
#if CF_LINK_NATIVE
        extern int native_value (int value);
#endif
        int main (string[] args) {
            var counter = new Counter (19);
            int answer = Fixture.read (counter.read ()) + Offset;
#if CF_LINK_NATIVE
            return native_value (answer);
#else
            return answer;
#endif
        }
    """)
    base = fixture(directory, "shared_base.vala", """
        namespace Fixture.Math {
            public class RootCounter {
                public struct Measurement { public int value; }
            }
            public class Middle : RootCounter {}
            private int adjustment () { return 1; }
        }
    """)
    for inputs in ((entry, helper, base), (base, helper, entry)):
        expect(run(CFABRIC, "--profile=posix", *inputs), code=42)
        expect(run(CFABRIC, "--profile=posix", "--link", *inputs), code=42)
    if hosted:
        exe = directory / "shared_program"
        expect(run(CFABRIC, "--profile=posix", entry, helper, base, "-o", exe))
        expect(run(exe), code=42)
        c_frontend = run(CFABRIC, "--lang=c", "--emit-only", "-e", "int main(void) {return 0;}")
        if c_frontend.returncode == 0:
            native = fixture(directory, "shared_native.c", "int native_value(int value) { return value; }")
            expect(run(CFABRIC, "--profile=posix", "--link", "-DCF_LINK_NATIVE",
                       entry, native, helper, base), code=42)
            expect(run(CFABRIC, "--profile=posix", "-DCF_LINK_NATIVE", "-o", exe, entry, native, helper, base))
            expect(run(exe), code=42)
    isolated = fixture(directory, "isolated.vala", "int check () { return twice (5); }")
    bad = run(CFABRIC, "--profile=posix", "--emit-only", entry, helper, base, isolated)
    assert bad.returncode == 1 and f"{isolated}:1:" in bad.stderr and "unknown function" in bad.stderr, bad.stderr

    private_base = fixture(directory, "private_base.vala", "class Parent { private Parent () {} }")
    private_child = fixture(directory, "private_child.vala", """
        class Child : Parent { public Child () { base (); } }
        void main () {}
    """)
    bad = run(CFABRIC, "--profile=posix", "--emit-only", private_child, private_base)
    assert bad.returncode == 1 and "private base constructor" in bad.stderr, bad.stderr

    assigned = fixture(directory, "assigned.vala", """
        void fill (out int number) { number = 20; }
        int main (string[] args) {
            int n, step, other;
            if (args.length == 1) n = 20;
            else n = 19;
            for (step = 0; step < 1; step++) {}
            switch (step) {
            case 1: other = 1; break;
            default: other = 0; break;
            }
            int output;
            fill (out output);
            return n + step + other + output;
        }
    """)
    expect(run(CFABRIC, "--profile=posix", assigned), code=42)
    expect(run(CFABRIC, "--profile=posix", "--lang=vala", "-e",
               "int main () { if (true) return 42; }"), code=42)

    bad_sources = (
        ("unassigned.vala",
         "int main (string[] args) { int n; if (args.length > 1) n = 42; return n; }",
         "possibly unassigned local variable 'n'"),
        ("do_assignment.vala",
         "int main () { int n; do { n = 42; } while (false); return n; }",
         "possibly unassigned local variable 'n'"),
        ("out_order.vala",
         "void fill(out int a, int b) { a = b; } void main() { int n; fill(out n, n); }",
         "possibly unassigned local variable 'n'"),
        ("private_method.vala",
         "class Counter { int read () { return 1; } } void main () { new Counter ().read (); }",
         "method 'read' is inaccessible"),
        ("protected_constructor.vala",
         "class Counter { protected Counter () {} } void main () { new Counter (); }",
         "constructor is inaccessible"),
        ("signature_visibility.vala",
         "internal class Counter {} public Counter create () { return new Counter (); } void main () {}",
         "less accessible"),
    )
    for name, source, diagnostic in bad_sources:
        path = fixture(directory, name, source)
        bad = run(CFABRIC, "--profile=posix", "--emit-only", path)
        assert bad.returncode == 1 and diagnostic in bad.stderr, bad.stderr

    contracts = fixture(directory, "source_contracts.vala", """
        abstract class BaseCounter {
            public int value;
            protected BaseCounter (int n)
                requires (n > 0) ensures (value == n) { value = n; }
            public virtual int round (int n)
                requires (n > 0) ensures (result > 0) { return n; }
            public abstract int read (int n)
                requires (n > 0) ensures (result > 20);
        }
        interface Calculable : BaseCounter {
            public abstract int adjust (int n)
                requires (n > 0) ensures (result > 0);
        }
        class ConcreteCounter : BaseCounter, Calculable {
            public ConcreteCounter (int n) { base (n); value++; }
            protected override int round (int input)
                requires (input < 3) { return input; }
            public override int read (int input) { return input; }
            public int adjust (int input) { return input; }
        }
        int main () {
#if CF_CHECK_FAILED_CHAIN
            if (new ConcreteCounter (0) != null) return 1;
#endif
            var counter = new ConcreteCounter (40);
            BaseCounter base_counter = counter;
            Calculable view = counter;
            base_counter.round (0);
            counter.round (3);
            base_counter.read (10);
            view.adjust (0);
            return counter.value + view.adjust (1);
        }
    """)
    have_gobject = shutil.which("pkg-config") and run("pkg-config", "--exists", "gobject-2.0").returncode == 0
    profiles = ("posix", "gobject") if have_gobject else ("posix",)
    for profile in profiles:
        checked = run(CFABRIC, f"--profile={profile}", "-DCF_CHECK_FAILED_CHAIN", contracts)
        expect(checked, code=42)
        for expression in ("n > 0", "input < 3", "result > 20"):
            assert expression in checked.stderr, checked.stderr
        no_opt = run(CFABRIC, f"--profile={profile}", "-DCF_CHECK_FAILED_CHAIN", contracts,
                     env={**os.environ, "CF_NO_OPT": "1"})
        expect(no_opt, code=42)
        if hosted:
            exe = directory / f"source_contracts_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-DCF_CHECK_FAILED_CHAIN", "-o", exe, contracts))
            expect(run(exe), code=42)

    if have_gobject:
        native_contracts = fixture(directory, "native_contracts.vala", """
            class NativeCounter : GLib.Object {
                public int value;
                public NativeCounter (int n) requires (n > 0) ensures (value == n) { value = n; }
            }
            int main () {
                if (new NativeCounter (0) != null) return 1;
                return new NativeCounter (42).value;
            }
        """)
        expect(run(CFABRIC, native_contracts), code=42)

    valac = shutil.which("valac")
    if valac and run(valac, "--version").stdout.strip() == "Vala 0.56.19":
        generated = directory / "upstream"
        generated.mkdir()
        for profile in profiles:
            reference = (valac, f"--profile={profile}", "-C", "-d", generated)
            for inputs in ((base, helper, entry), (assigned,), (contracts,)):
                result = run(*reference, *inputs)
                assert result.returncode == 0, result.stderr
            if hosted and profile == "gobject":
                exe = generated / "upstream_contracts"
                result = run(valac, "-o", exe, contracts, cwd=generated)
                assert result.returncode == 0, result.stderr
                expect(run(exe), code=42)
            for name, _, _ in bad_sources:
                assert run(*reference, directory / name).returncode != 0
            assert run(*reference, private_child, private_base).returncode != 0


def test_array_membership(directory, hosted):
    source = fixture(directory, "array_membership.vala", """
        int calls = 0;
        int needle () { calls++; return 42; }
        int[] values () { calls *= 2; return {1, 23, 42}; }
        struct Entry {
            public int id;
            public string label;
            public Entry (int id, string label) { this.id = id; this.label = label; }
        }
        int main () {
            string?[] letters = {"a", null, "last"};
            string word = "%s".printf ("last");
            if (!(null in letters) || !(word in letters) || "other" in letters) return 1;
            int[] empty = {};
            if (42 in empty || !(needle () in values ()) || calls != 1) return 2;
            int? number = null;
            int[] plain = {1, 23, 42};
            if (number in plain) return 3;
            number = 42;
            if (!(number in plain)) return 4;
            int[,] matrix = {{1, 2}, {3, 42}};
            if (!(2 | 40 in matrix) || 7 in matrix) return 5;
            Entry[] entries = {Entry (1, "yes"), Entry (2, "no"), Entry (2, "yes")};
            if (!(Entry (2, "yes") in entries) || Entry (3, "yes") in entries) return 6;
            return 42;
        }
    """)
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source), code=42)
    if hosted:
        executable = directory / "array_membership"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)
    invalid = run(CFABRIC, "--lang=vala", "-e", "bool invalid () { return 1 in 2; }")
    expect(invalid, code=1)
    assert "membership requires an array, string, or flags enum on the right" in invalid.stderr


def test_custom_indexing(directory, hosted):
    source = fixture(directory, "custom_indexing.vala", """
        int order;
        class Grid : Object {
            int value;
            public new int get (int row, int column) { return value + row + column; }
            public new void set (int row, int column, int item, bool adjust = true) {
                value = adjust ? item - row - column : item;
            }
            public bool contains (int item) { return item == value; }
        }
        int step (int digit) { order = order * 10 + digit; return digit; }
        Grid mark (Grid grid) { step (1); return grid; }
        int main () {
            var grid = new Grid ();
            mark (grid)[step (2), step (3)] = step (4);
            assert (grid[2, 3] == 4);
#if CHECK_INDEX_ORDER
            assert (order == 1234);
#endif
            grid[1, 2] += 42;
            assert (grid[1, 2] == 42);
            var probe = new Grid ();
            probe[0, 0] = 2;
            order = 0;
            assert (step (2) in mark (probe));
            assert (order == 12);
            return 42;
        }
    """)
    # valac emits the step calls as C arguments, whose evaluation order is unspecified.
    check_order = "-DCHECK_INDEX_ORDER"
    expect(run(CFABRIC, check_order, source), code=42)
    if hosted:
        executable = directory / "custom_indexing"
        expect(run(CFABRIC, check_order, "-o", executable, source))
        expect(run(executable), code=42)
    valac = shutil.which("valac")
    if valac:
        reference = directory / "custom_indexing_reference"
        expect(run(valac, "--disable-warnings", "-o", reference, source, cwd=directory))
        expect(run(reference), code=42)


def test_posix_realpath(directory, hosted):
    source = fixture(directory, "posix_realpath.vala", """
        int main () {
            string? path = Posix.realpath ("/./");
            if (path != "/" || Posix.realpath ("/", null) != "/") return 1;
            return Posix.realpath ("") == null ? 42 : 2;
        }
    """)
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", "--pkg", "posix", source), code=42)
    if hosted:
        executable = directory / "posix_realpath"
        expect(run(CFABRIC, "--pkg", "posix", "-o", executable, source))
        expect(run(executable), code=42)


def test_posix_stat(directory, hosted):
    source = fixture(directory, "posix_stat.vala", """
        int main (string[] args) {
            int fd = Posix.open (args[1], Posix.O_RDONLY);
            if (fd < 0) return 1;
            Posix.Stat status;
            int rc = Posix.fstat (fd, out status);
            Posix.close (fd);
            if (rc != 0 || status.st_size != 4 || status.st_uid != Posix.geteuid ()) return 2;
            Posix.Stat copy = status;
            if ((copy.st_mode & 0777) != 0600 || !Posix.S_ISREG (copy.st_mode) || Posix.S_ISDIR (copy.st_mode))
                return 3;
            Posix.Stat root;
            if (Posix.stat ("/", out root) != 0) return 4;
            return Posix.S_ISDIR (root.st_mode) && !Posix.S_ISREG (root.st_mode) ? 42 : 5;
        }
    """)
    sample = fixture(directory, "stat_input", "test")
    sample.chmod(0o600)
    expect(run(CFABRIC, "--pkg", "posix", source, sample), code=42)
    if hosted:
        executable = directory / "posix_stat"
        expect(run(CFABRIC, "--pkg", "posix", "-o", executable, source))
        expect(run(executable, sample), code=42)


def test_flags_membership(directory, hosted):
    source = fixture(directory, "flags_membership.vala", """
        [Flags]
        public enum Modes { NONE = 0, SAVE, READ, WRITE }
        int main () {
            Modes modes = Modes.SAVE | Modes.READ;
            if (!(Modes.NONE in modes) || Modes.WRITE in modes) return 1;
            if (!((Modes.SAVE | Modes.READ) in modes)) return 2;
            return !((Modes.SAVE | Modes.WRITE) in modes) ? 42 : 3;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "flags_membership"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_native_inherited_property(directory, hosted):
    source = fixture(directory, "native_inherited_property.vala", """
        class Viewer : GLib.Application {
            public bool test_id () { return application_id == "example.Viewer"; }
        }
        int main () {
            var viewer = new Viewer ();
            viewer.set_application_id ("example.Viewer");
            if (!viewer.test_id ()) return 1;
            SimpleAction? action = new SimpleAction ("test", null);
            bool? enabled = action?.enabled;
            action = null;
            return (enabled ?? false) && action?.enabled == null ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_inherited_property"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_large_vapi(directory):
    methods = "".join(f"public int sample{i} ();\n" for i in range(4200))
    fixture(directory, "large-binding.vapi", "namespace Large {\n" + methods + "}\n")
    source = fixture(directory, "large_binding.vala", "int main () { return 42; }")
    expect(run(CFABRIC, "--pkg", "large-binding", "--vapidir", directory, "--emit-only", source))


def test_hash_table_iterator(directory, hosted):
    source = fixture(directory, "hash_table_iterator.vala", """
        int main () {
            var values = new HashTable<int, Object> (direct_hash, direct_equal);
            Object? value = new Object ();
            WeakRef weak = WeakRef (value);
            values.insert (40, value);
            value = null;
            HashTableIter<int, Object> iter = HashTableIter<int, Object> (values);
            if (iter.get_hash_table () != values) return 1;
            int key;
            if (!iter.next (out key, out value) || key != 40) return 2;
            iter.remove ();
            if (weak.get () == null || iter.next (null, null)) return 3;
            value = null;
            return weak.get () == null ? key + 2 : 4;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "hash_table_iterator"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_hash_collection_foreach(directory, hosted):
    source = fixture(directory, "hash_collection_foreach.vala", """
        int main () {
            var values = new HashTable<int, string> (direct_hash, direct_equal);
            values.insert (-3, "one");
            values.insert (30, "two");
            var unique = new GenericSet<string> (str_hash, str_equal);
            unique.add ("value");
            unique.add ("more");
            int total = 0;
            values.foreach ((key, value) => { total += key + value.length; });
            unique.foreach ((value) => { total += value.length; });
            return total;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "hash_collection_foreach"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_hash_collection_foreach_remove(directory, hosted):
    source = fixture(directory, "hash_collection_foreach_remove.vala", """
        class Marker : Object {
            public bool discard;
            public Marker (bool discard) { this.discard = discard; }
        }
        int main () {
            var entries = new HashTable<int, Marker> (direct_hash, direct_equal);
            Marker? removed = new Marker (true);
            WeakRef marker = WeakRef (removed);
            entries.insert (1, removed);
            entries.insert (42, new Marker (false));
            entries.insert (100, new Marker (true));
            removed = null;
            int minimum = 5;
            uint removed_count = entries.foreach_remove ((key, value) => key < minimum || value.discard);
            if (removed_count != 2 || marker.get () != null) return 1;
            if (entries.foreach_remove ((key, value) => false) != 0 || entries.size () != 1) return 2;
            int total = 0;
            entries.foreach ((key, value) => { total += key; });
            return total;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "hash_collection_foreach_remove"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_unowned_struct_foreach(directory, hosted):
    source = fixture(directory, "unowned_struct_foreach.vala", """
        struct Entry {
            public string label;
            public Object object;
        }
        Entry[] make_entries (Object object) { return {{"value", object}}; }
        int main () {
            Object object = new Object ();
            foreach (unowned Entry entry in make_entries (object)) {
                if (entry.label != "value" || entry.object != object) return 1;
            }
            return 42;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "unowned_struct_foreach"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_unowned_foreach(directory, hosted):
    source = fixture(directory, "unowned_foreach.vala", """
        int main () {
            var items = new GenericArray<Object> ();
            Object? value = new Object ();
            WeakRef weak = WeakRef (value);
            items.add (value);
            value = null;
            foreach (unowned var item in items) {
                items.remove (item);
                return weak.get () == null ? 42 : 1;
            }
            return 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "unowned_foreach"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_boxed_hash_keys(directory, hosted):
    source = fixture(directory, "boxed_hash_keys.vala", """
        int main () {
            var ids = new HashTable<int64?, bool> (int64_hash, int64_equal);
            int64 id = 0x7ffffffffffffff0L;
            int64 other = 0x1fffffff0L;
            ids.insert (id, true);
            ids.insert (other, true);
            if (!ids.contains (id) || !ids.contains (other) || ids.contains (id - 1)) return 1;
            if (!ids.remove (id) || ids.size () != 1) return 2;
            return ids.lookup (other) ? 42 : 3;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "boxed_hash_keys"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_string_constants(directory, hosted):
    source = fixture(directory, "native_string_constants.vala", """
        const string COMBINED = GLib.FileAttribute.STANDARD_SIZE + "," + FileAttribute.STANDARD_NAME;
        int main () {
            if (COMBINED != "standard::size,standard::name") return 1;
            return GLib.FileAttribute.STANDARD_SIZE == "standard::size" ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_string_constants"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_enum_constants(directory, hosted):
    fixture(directory, "plain-enum.h", """
        enum { AUDIT_MODE_FIRST = -7, AUDIT_CUSTOM = 42, AUDIT_BITS_HIGH = (1u << 31) };
    """)
    fixture(directory, "plain-enum.vapi", """
        [CCode (cheader_filename = "plain-enum.h", lower_case_cprefix = "audit_")]
        namespace PlainEnum {
            [CCode (has_type_id = false)]
            public enum Mode { FIRST, [CCode (cname = "AUDIT_CUSTOM")] OTHER }
            [Flags]
            public enum Bits { HIGH }
        }
    """)
    source = fixture(directory, "native_enum_constants.vala", """
        const int ANSWER = (int) PlainEnum.Mode.OTHER;
        int main () {
            if ((int) PlainEnum.Mode.FIRST != -7) return 1;
            if ((uint) PlainEnum.Bits.HIGH != 0x80000000u) return 2;
            return ANSWER;
        }
    """)
    command = (CFABRIC, "--profile=posix", "--pkg", "plain-enum",
               "--vapidir", directory, "-I", directory)
    expect(run(*command, source), code=42)
    if hosted:
        executable = directory / "native_enum_constants"
        expect(run(*command, "-o", executable, source))
        expect(run(executable), code=42)


def test_regex_literals(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or not shutil.which("valac") or run(pkg_config, "--exists", "glib-2.0").returncode:
        return

    source = fixture(directory, "regex_literals.vala", r'''
        GLib.Regex url () { return /^https?:\/\/([^\/]+)$/i; }

        int main () {
            int value = 84 /* division after a comment */ / 2;
            value /= 2;
            var regex = url ();
            if (regex != url () || !regex.match ("HTTPS://example.org")) return 1;
            if (!/^ a . b $/xms.match ("z\na\nb\nz")) return 2;
            if (!/^@@ -([0-9]+) \+/.match ("@@ -12 +")) return 3;
            try {
                GLib.MatchInfo result;
                if (!/https?:\/\/([^\/]+)/io.match_full ("-HTTP://site/path", -1, 1,
                        GLib.RegexMatchFlags.ANCHORED, out result)) return 4;
                if (result.fetch (1) != "site") return 5;
            } catch (GLib.RegexError error) { return 6; }
            return value * 2;
        }
    ''')
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "regex_literals"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)

    for literal, diagnostic in (
        ("/[/", "invalid regular expression"),
        ("/abc", "unterminated regex literal"),
        ("/abc/ii", "duplicate regex modifier"),
        ("/abc/q", "unknown regex modifier"),
    ):
        result = run(CFABRIC, "--lang=vala", "--emit-only", "-e",
                     "void main () { var regex = " + literal + "; }")
        expect(result, code=1)
        assert diagnostic in result.stderr, result.stderr


def test_struct_initializers(directory, hosted):
    source = fixture(directory, "struct_initializers.vala", """
        public struct Point { public int x; public int y; }
        public struct Cell {
            public string label;
            public Point point;
            public int[] widths;
            public Cell (string initial) { label = initial; }
        }
        Cell make_cell () {
            return Cell ("before") {
                label = "after", point = Point () { x = 20, y = 22 }, widths = {7, 9},
            };
        }
        int main () {
            Cell cell = make_cell ();
            if (cell.label != "after" || cell.widths.length != 2 || cell.widths[1] != 9) return 1;
            return cell.point.x + cell.point.y;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "struct_initializers"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_utf8_byte_copy(directory, hosted):
    source = fixture(directory, "utf8_byte_copy.vala", """
        int main () {
            string word = "aλ";
            char[] bytes = word.to_utf8 ();
            if (bytes.length != 3 || (uint8) bytes[1] != 206) return 1;
            bytes[0] = 'b';
            if ((string) bytes != "bλ" || word != "aλ") return 2;
            if ("".to_utf8 ().length != 0) return 3;
            return (string) "%s".printf (word).to_utf8 () == "aλ" ? 42 : 4;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "utf8_byte_copy"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_glib_variadic_sentinel(directory, hosted):
    source = fixture(directory, "glib_variadic_sentinel.vala", """
        int main () {
            string root = "/tmp";
            string directory = GLib.Path.build_filename (root, "alpha");
            string nested = GLib.Path.build_filename (directory, "beta", "file");
            return nested == "/tmp/alpha/beta/file" && Path.build_filename (root) == root ? 42 : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "glib_variadic_sentinel"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_variadic_objects(directory, hosted):
    source = fixture(directory, "native_variadic_objects.vala", """
        int main () {
            var fields = new VariantBuilder (new VariantType ("a{sv}"));
            fields.add ("{sv}", "value", new Variant.int32 (42));
            return fields.end ().lookup_value ("value", new VariantType ("i")).get_int32 ();
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_variadic_objects"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_emit_signal_by_name(directory, hosted):
    source = fixture(directory, "emit_signal_by_name.vala", """
        class Channel : Object {
            public signal void reset ();
            public signal void report (int amount);
        }
        int main () {
            var channel = new Channel ();
            int total = 100;
            channel.reset.connect (() => { total = 0; });
            channel.report.connect ((amount) => { total += amount; });
            Signal.emit_by_name (channel, "reset");
            GLib.Signal.emit_by_name (channel, "report", 42);
            return total;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "emit_signal_by_name"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_variadic_outputs(directory, hosted):
    source = fixture(directory, "native_variadic_outputs.vala", """
        int main () {
            var tuple = new Variant ("(ibsi)", 20, true, "ready", 22);
            int left, right;
            bool ok;
            string text = "before";
            tuple.get ("(ibsi)", out left, out ok, out text, out right);
            if (!ok || text != "ready") return 1;
            return left + right;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_variadic_outputs"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_consuming_calls(directory, hosted):
    if not hosted:
        return
    bridge = fixture(directory, "consuming_calls.c", """
        #include <stdarg.h>
        static int value;
        int *new_handle(void) { value = 0; return &value; }
        void close_handle(int *handle) { ++*handle; }
        int close_count(void) { return value; }
        int sum_until_end(int first, ...) {
            va_list args;
            va_start(args, first);
            for (int i = 0; i < 10; ++i) {
                int next = va_arg(args, int);
                if (next == -1) break;
                first += next;
            }
            va_end(args);
            return first;
        }
    """)
    fixture(directory, "consuming-calls.vapi", """
        namespace Native {
            [Compact, CCode (free_function = "close_handle")]
            public class Handle {
                [CCode (cname = "new_handle")]
                public Handle ();
                [DestroysInstance, CCode (cname = "close_handle")]
                public void close ();
            }
            [CCode (cname = "close_count")]
            public int close_count ();
            [CCode (cname = "sum_until_end", sentinel = "-1")]
            public int sum (int first, ...);
        }
    """)
    source = fixture(directory, "consuming_calls.vala", """
        int main () {
            {
                var handle = new Native.Handle ();
                handle.close ();
            }
            return Native.close_count () == 1 ? Native.sum (12, 30) : 1;
        }
    """)
    object_file = directory / "consuming_calls.o"
    executable = directory / "consuming_calls"
    expect(run("cc", "-c", "-o", object_file, bridge))
    expect(run(CFABRIC, "--pkg", "consuming-calls", "--vapidir", directory,
               "-o", executable, source, object_file))
    expect(run(executable), code=42)


def test_native_c_header_bridge(directory, hosted):
    if not hosted or platform.machine() not in ("arm64", "aarch64"):
        return
    fixture(directory, "native_inline.h", """
        static inline int inline_scale(int value) { return value * SCALE; }
        #define inline_offset(value) ((value) + 2)
    """)
    source = fixture(directory, "native_inline.vala", """
        [CCode (cname = "inline_scale", cheader_filename = "native_inline.h")]
        extern int scale (int value);
        [CCode (cname = "inline_offset", cheader_filename = "native_inline.h")]
        extern int offset (int value);
        int main () { return offset (scale (20)); }
    """)
    args = (CFABRIC, "--profile=posix", "--vala-c-header=native_inline.h", "-I", directory, "-DSCALE=2")
    obj = directory / "native_inline.o"
    executable = directory / "native_inline"
    expect(run(*args, "-c", "-o", obj, source))
    expect(run("cc", "-o", executable, obj))
    expect(run(executable), code=42)
    expect(run(*args, "-o", executable, source))
    expect(run(executable), code=42)


def test_explicit_c_namespace_prefix(directory, hosted):
    source = fixture(directory, "explicit_c_namespace_prefix.vala", """
        [CCode (lower_case_cprefix = "ll")]
        namespace Native {
            public extern int64 abs (int64 x);
        }
        int main () {
            return (int) Native.abs (-21) + (int) Math.fabs (-21.0);
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "explicit_c_namespace_prefix"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_glib_log_macros(directory, hosted):
    source = fixture(directory, "glib_log_macros.vala", """
        int main () {
            GLib.warning ("parsed: %d", 42);
            debug ("selected: %s", "account");
            return 42;
        }
    """)
    env = {**os.environ, "G_MESSAGES_DEBUG": "all"}
    args = (CFABRIC, "--pkg", "glib-2.0")
    result = run(*args, source, env=env)
    assert result.returncode == 42 and "parsed: 42" in result.stderr, result
    assert "selected: account" in result.stdout + result.stderr, result
    if hosted:
        executable = directory / "glib_log_macros"
        expect(run(*args, "-o", executable, source))
        result = run(executable, env=env)
        assert result.returncode == 42 and "parsed: 42" in result.stderr, result
        assert "selected: account" in result.stdout + result.stderr, result


def test_native_namespace_prefixes(directory, hosted):
    source = fixture(directory, "native_namespace_prefixes.vala", """
        int check () throws GLib.Error {
            if (Path.get_basename ("/tmp/file") != "file" || !GLib.Path.is_absolute ("/tmp")) return 1;
            uint8[] decoded = GLib.Base64.decode ("MzQ=");
            if (decoded.length != 2 || decoded[0] != 51 || decoded[1] != 52) return 2;
            if (!GLib.Uuid.string_is_valid (GLib.Uuid.string_random ())) return 3;
            int value = 0;
            GLib.AtomicInt.set (ref value, 42);
            return GLib.AtomicInt.get (ref value);
        }
        int main () { try { return check (); } catch (GLib.Error e) { return 4; } }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_namespace_prefixes"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_glib_string_comparison(directory, hosted):
    source = fixture(directory, "glib_string_comparison.vala", """
        int main () {
            if (strcmp (null, null) != 0 || GLib.strcmp (null, "a") >= 0) return 1;
            return strcmp ("z", null) > 0 && strcmp ("a", "z") < 0 ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "glib_string_comparison"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_glib_string_hash(directory, hosted):
    source = fixture(directory, "glib_string_hash.vala", """
        int main () {
            string word = "aλ";
            if (str_hash ("") != 5381 || GLib.str_hash (word) != word.hash ()) return 1;
            return GLib.str_hash ("%s".printf (word)) != str_hash ("") ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "glib_string_hash"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_character_methods(directory, hosted):
    source = fixture(directory, "character_methods.vala", """
        int main () {
            string word = "7_Aλ";
            if (!word[0].isdigit () || word[1].isalnum () || !word[2].isalpha ()) return 1;
            if (word[3].isalpha () || word[2].tolower () != 'a' || word[0].digit_value () != 7) return 2;
            unichar wide = 29483, mark = 769, letter = 955, invalid = 0x110000;
            if (!wide.iswide () || !mark.iszerowidth () || invalid.validate ()) return 3;
            return letter.isalpha () && letter.toupper ().to_string () == "Λ" ? 42 : 4;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "character_methods"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_utf8_character_iteration(directory, hosted):
    source = fixture(directory, "utf8_character_iteration.vala", """
        int main () {
            string word = "aλ猫";
            if (word.get_char () != 'a' || word.get_char (1).to_string () != "λ") return 1;
            int index = 0, count = 0;
            unichar code;
            while (word.get_next_char (ref index, out code)) {
                if (code != word.get_char (word.index_of_nth_char (count))) return 2;
                count++;
            }
            if (count != 3 || index != 6 || code != 0) return 3;
            while (word.get_prev_char (ref index, out code)) {
                if (code != word.get_char (word.index_of_nth_char (--count))) return 4;
            }
            return count == 0 && index == 0 && code == 0 ? 42 : 5;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "utf8_character_iteration"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_utf8_struct_append(directory, hosted):
    source = fixture(directory, "utf8_struct_append.vala", """
        public struct Tile {
            public string text;
            public string? link;
            public int width;
        }
        public class TileRow : GLib.Object {
            internal Tile[] tiles = {};
            private int unused = 10;
            public void append (string text) {
                string valid = text.make_valid ();
                int index = 0;
                unichar c;
                while (valid.get_next_char (ref index, out c)) {
                    tiles += Tile () { text = c.to_string (), width = 1 };
                }
            }
        }
        int main () {
            var row = new TileRow ();
            row.append ("welcome");
            return row.tiles.length == 7 && row.tiles[6].text == "e" ? 42 : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "utf8_struct_append"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_octal_escapes(directory, hosted):
    source = fixture(directory, "octal_escapes.vala", r"""
        int main () {
            string terminal = "\0332\007\011\01z";
            string end = "end\0ignored";
            return terminal.length == 6 && terminal[0] == 27 && terminal[1] == '2' &&
                   terminal[2] == 7 && terminal[3] == '\011' && terminal[4] == 1 &&
                   terminal[5] == 'z' && end == "end" ? 42 : 1;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "octal_escapes"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_utf8_character_offsets(directory, hosted):
    source = fixture(directory, "utf8_character_offsets.vala", """
        int main () {
            string word = "aλ猫";
            if (word.index_of_nth_char (0) != 0 || word.index_of_nth_char (1) != 1)
                return 1;
            if (word.index_of_nth_char (2) != 3 || word.index_of_nth_char (3) != 6)
                return 2;
            return "%s!".printf (word).index_of_nth_char (4) == 7 ? 42 : 3;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "utf8_character_offsets"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_string_membership(directory, hosted):
    source = fixture(directory, "string_membership.vala", """
        int main () {
            string word = "aλbc";
            if (!("λ" in word) || "ab" in word || !("" in "")) return 1;
            return ("%s".printf ("bc") in "%s".printf (word)) ? 42 : 2;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "string_membership"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_native_list_data(directory, hosted):
    source = fixture(directory, "native_list_data.vala", """
        SList<string> make_words () {
            SList<string> words = new SList<string> ();
            words.append ("word".dup ());
            return (owned) words;
        }
        int main () {
            SList<string> words = make_words ();
            unowned string first = words.data;
            return first == "word" && make_words ().data == "word" ? 42 : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_list_data"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_list_results(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "json-glib-1.0").returncode:
        return
    source = fixture(directory, "native_list_results.vala", """
        int main () {
            var object = new Json.Object ();
            object.set_string_member ("key", "value");
            object.set_string_member ("more", "also");
            int count = 0;
            foreach (unowned string key in object.get_members ()) {
                if (key != "key" && key != "more") return 1;
                count++;
            }
            GLib.List<weak Json.Node>? values = object.get_values ();
            foreach (unowned Json.Node value in values) {
                if (value.get_string () != "value" && value.get_string () != "also") return 2;
                count++;
            }
            if (count != 4 || object.get_string_member ("key") != "value") return 3;
            return new Json.Object ().get_members () == null ? 42 : 4;
        }
    """)
    args = (CFABRIC, "--pkg", "json-glib-1.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_list_results"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_json_boxed_ownership(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    valac = shutil.which("valac")
    if not pkg_config or not valac or run(pkg_config, "--exists", "json-glib-1.0").returncode:
        return

    source = fixture(directory, "json_boxed_ownership.vala", r"""
        Json.Node? rpc_result () throws GLib.Error {
            var parser = new Json.Parser ();
            parser.load_from_data ("{\"jsonrpc\":\"2.0\",\"result\":42}");
            unowned Json.Node? result = parser.get_root ().get_object ().get_member ("result");
            Json.Node? saved = result;
            parser.load_from_data ("{}");
            return saved;
        }

        int main () {
            try {
                Json.Node? node = rpc_result ();
                if (node == null || node.get_int () != 42) return 1;
                {
                    Json.Node? alias = node;
                    alias.set_int (41);
                    if (node.get_int () != 41) return 2;
                    var copy = node.copy ();
                    if (copy.get_int () != 41) return 3;
                }
                Json.Node? empty = null;
                Json.Node? copy_of_null = empty;
                return copy_of_null == null ? (int) node.get_int () + 1 : 4;
            } catch (GLib.Error error) { return 5; }
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    command = (CFABRIC, "--pkg", "json-glib-1.0")
    expect(run(*command, source, env=env), code=42)
    if hosted:
        executable = directory / "json_boxed_ownership"
        expect(run(*command, "-o", executable, source))
        expect(run(executable, env=env), code=42)
    reference = directory / "json_boxed_reference"
    expect(run(valac, "--pkg", "json-glib-1.0", "-o", reference, source, cwd=directory))
    expect(run(reference, env=env), code=42)


def test_errors(directory, hosted):
    source = fixture(directory, "errors.vala", r"""
        public errordomain AuditError { BAD = 7, OTHER }
        delegate int Operation (int value) throws AuditError;
        abstract class Runner {
            public abstract int run (int value) throws AuditError;
        }
        class AuditRunner : Runner {
            public override int run (int value) throws AuditError {
                if (value == 1) throw new AuditError.BAD ("bad %d", value);
                throw new AuditError.OTHER ("literal % text");
            }
        }
        int rethrow (Operation step, ref int cleanup) throws AuditError {
            try {
                try { return step (1); }
                catch (AuditError.BAD error) { throw error; }
                finally { cleanup += 2; }
            } finally { cleanup *= 2; }
        }
        int by_value (ref int value) {
            try { return value; }
            finally { value += 5; }
        }
        int main () {
            int offset = 0;
            Operation step = (value) => new AuditRunner ().run (value + offset);
            int cleanup = 10;
            try { rethrow (step, ref cleanup); return 1; }
            catch (AuditError.OTHER error) { return 2; }
            catch (GLib.Error error) {
                if (!(error is AuditError.BAD) || error.code != 7 || error.message != "bad 1")
                    return 3;
            }
            if (cleanup != 24 || by_value (ref cleanup) != 24 || cleanup != 29) return 4;
            int n = 0;
            for (int i = 0; i < 3; i++) {
                try {
                    if (i == 0) continue;
                    break;
                } finally { n += 4; }
            }
            try { step (2); return 5; }
            catch (AuditError.OTHER error) {
                if (error.copy ().message != "literal % text") return 6;
            } catch { return 7; }
            return n + cleanup + 5;
        }
    """)
    rejected = (
        ('int f () throws int { return 0; }', "expected an error domain"),
        ('errordomain AuditError { BAD } void main () throws AuditError {}', "main cannot throw errors"),
        ('errordomain AuditError { BAD } void main () { try {} finally {return;} }', "jump out of finally"),
        ('errordomain AuditError { BAD } void main () { try {} catch {} catch (AuditError e) {} }',
         "unreachable catch clause"),
        ('errordomain AuditError { BAD } void main () { throw new AuditError.MISSING ("bad"); }',
         "unknown error code"),
        ('void main () { throw 7; }', "throw requires an error"),
    )
    expect(run(CFABRIC, "--profile=posix", "--lang=vala", "-e",
               "errordomain AuditError { BAD = 42 } int main () { return AuditError.BAD; }"), code=42)
    posix = run(CFABRIC, "--profile=posix", "--emit-only", source)
    assert posix.returncode == 1 and "not supported in the POSIX profile" in posix.stderr, posix.stderr
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "glib-2.0", "gobject-2.0").returncode:
        return

    for snippet, diagnostic in rejected:
        result = run(CFABRIC, "--emit-only", "--lang=vala", "-e", snippet)
        assert result.returncode == 1 and diagnostic in result.stderr, result.stderr
    for extra_env in ({}, {"CF_NO_OPT": "1"}):
        expect(run(CFABRIC, source, env={**os.environ, **extra_env}), code=42)

    error_type = fixture(directory, "error_type.vala", """
        namespace Demo {
            public errordomain ProbeError { NEGATIVE = -2, LONG_WORD = 41, AFTER, ALIAS = 41 }
        }
        int main () {
            return typeof (Demo.ProbeError) == typeof (GLib.Error) &&
                   typeof (Demo.ProbeError).name () == "GError" ? 42 : 1;
        }
    """)
    expect(run(CFABRIC, error_type), code=42)
    if hosted:
        bridge = fixture(directory, "error_type_check.c", """
            #include <glib-object.h>
            #include <string.h>

            GType demo_probe_error_get_type(void);
            GQuark demo_probe_error_quark(void);
            int check_error_type(void) {
                GType type = demo_probe_error_get_type();
                if (!G_TYPE_IS_ENUM(type) || type != demo_probe_error_get_type() ||
                    strcmp(g_type_name(type), "DemoProbeError") != 0 ||
                    strcmp(g_quark_to_string(demo_probe_error_quark()), "demo-probe-error-quark") != 0) return 2;
                GEnumClass *klass = g_type_class_ref(type);
                GEnumValue *negative = g_enum_get_value_by_name(klass, "DEMO_PROBE_ERROR_NEGATIVE");
                GEnumValue *long_word = g_enum_get_value_by_nick(klass, "long-word");
                GEnumValue *alias = g_enum_get_value_by_name(klass, "DEMO_PROBE_ERROR_ALIAS");
                GEnumValue *after = g_enum_get_value(klass, 42);
                int result = negative && negative->value == -2 && long_word && long_word->value == 41 &&
                             alias && alias->value == 41 && after && strcmp(after->value_nick, "after") == 0 ? 42 : 3;
                g_type_class_unref(klass);
                return result;
            }
        """)
        probe = fixture(directory, "error_type_check.vala", error_type.read_text().replace(
            "int main () {", "extern int check_error_type ();\nint main () {").replace(
            '== "GError" ? 42 : 1;', '== "GError" ? check_error_type () : 1;'))
        obj = directory / "error_type_check.o"
        exe = directory / "error_type_check"
        flags = shlex.split(run("pkg-config", "--cflags", "gobject-2.0").stdout)
        expect(run("cc", "-c", "-o", obj, bridge, *flags))
        expect(run(CFABRIC, "-o", exe, probe, obj))
        expect(run(exe, env={**os.environ, "G_DEBUG": "fatal-warnings"}), code=42)

    ownership = fixture(directory, "error_cleanup.vala", r"""
        errordomain CleanupError { BAD }
        class LifetimeGuard {
            public static int closed;
            public LifetimeGuard () {}
            public LifetimeGuard.failed () throws CleanupError { throw new CleanupError.BAD ("bad"); }
            ~LifetimeGuard () { closed++; }
        }
        int fail (out int value) throws CleanupError {
            var guard = new LifetimeGuard ();
            value = 99;
            throw new CleanupError.BAD ("bad");
        }
        int consume (LifetimeGuard guard, int value) { return value; }
        int main () {
            int value = 42;
            try { consume (new LifetimeGuard (), fail (out value)); return 1; }
            catch (CleanupError error) {}
            if (value != 42 || LifetimeGuard.closed != 2) return 2;
            try { var failed = new LifetimeGuard.failed (); return 3; }
            catch (CleanupError error) {}
            return 39 + LifetimeGuard.closed;
        }
    """)
    expect(run(CFABRIC, ownership), code=42)
    uncaught = run(CFABRIC, "--lang=vala", "-e", """
        errordomain UncaughtError { FAILED }
        void fail () throws UncaughtError { throw new UncaughtError.FAILED ("failed outside a handler"); }
        int main () { fail (); return 42; }
    """)
    expect(uncaught, code=255)
    assert "unhandled error 'UncaughtError'" in uncaught.stderr and "failed outside a handler" in uncaught.stderr

    if hosted:
        exe = directory / "error_program"
        expect(run(CFABRIC, "-o", exe, source))
        expect(run(exe), code=42)
        native = fixture(directory, "error_bridge.c", r"""
            #include <glib.h>
            extern GQuark audit_error_quark (void);
            extern int parse_value (gint, GError **);

            int read_native (gint value, GError **error) {
                if (value == 3) {
                    g_set_error_literal (error, audit_error_quark (), 7, "native error");
                    return -1;
                }
                return value;
            }

            int check_vala_error (void) {
                GError *error = NULL;
                gint result = parse_value (3, &error);
                gboolean matched = g_error_matches (error, audit_error_quark (), 7);
                g_clear_error (&error);
                return result == -1 && matched && parse_value (3, NULL) == -1 ? 42 : 1;
            }
        """)
        native_source = fixture(directory, "native_errors.vala", r"""
            public errordomain AuditError { BAD = 7 }
            extern int read_native (int value) throws AuditError;
            extern int check_vala_error ();
            public int parse_value (int value) throws AuditError { return read_native (value); }
            int main () {
                if (check_vala_error () != 42) return 1;
                try { parse_value (3); return 2; }
                catch (AuditError error) { return error.message == "native error" ? 42 : 3; }
            }
        """)
        c_flags = shlex.split(run("pkg-config", "--cflags", "glib-2.0").stdout)
        native_obj = directory / "error_bridge.o"
        expect(run("cc", "-c", *c_flags, "-o", native_obj, native))
        expect(run(CFABRIC, "-o", exe, native_source, native_obj))
        expect(run(exe), code=42)

    valac = shutil.which("valac")
    if valac and run(valac, "--version").stdout.strip() == "Vala 0.56.19":
        generated = directory / "upstream_errors"
        generated.mkdir()
        oracle = run(valac, "-C", "-d", generated, source)
        assert oracle.returncode == 0, oracle.stderr
        if hosted:
            exe = generated / "upstream_program"
            oracle = run(valac, "-o", exe, source, cwd=generated)
            assert oracle.returncode == 0, oracle.stderr
            expect(run(exe), code=42)
        stock = fixture(directory, "stock_error.vala", f"""
            int main () {{
                try {{ var dir = GLib.Dir.open ("{directory / 'missing'}"); return 1; }}
                catch (GLib.FileError.NOENT error) {{ return 42; }}
                catch {{ return 2; }}
            }}
        """)
        expect(run(CFABRIC, "--pkg", "glib-2.0", stock), code=42)
        if run("pkg-config", "--exists", "gio-2.0").returncode == 0:
            gio = fixture(directory, "gio_error.vala", f"""
                int main () {{
                    var file = GLib.File.new_for_path ("{directory / 'missing'}");
                    try {{ var input = file.read (); return 1; }}
                    catch (GLib.IOError.NOT_FOUND error) {{ return 42; }}
                    catch {{ return 2; }}
                }}
            """)
            expect(run(CFABRIC, "--pkg", "gio-2.0", gio), code=42)


def test_imported_dispatch(directory, hosted):
    if not shutil.which("valac") or not shutil.which("pkg-config"):
        return
    if run("pkg-config", "--exists", "gio-2.0").returncode:
        return
    source = fixture(directory, "imported_interface.vala", """
        class ReadyObject : GLib.Object, GLib.Initable {
            public bool GLib.Initable.init (GLib.Cancellable? cancellable) throws GLib.Error {
                return cancellable == null;
            }
        }
        int main () {
            GLib.Initable object = new ReadyObject ();
            try { return object.init (null) ? 42 : 1; }
            catch { return 2; }
        }
    """)
    for options in ({}, {"CF_NO_OPT": "1"}):
        expect(run(CFABRIC, "--pkg", "gio-2.0", source, env={**os.environ, **options}), code=42)
    missing = fixture(directory, "missing_interface.vala", """
        class MissingInit : GLib.Object, GLib.Initable {}
        void main () {}
    """)
    rejected = run(CFABRIC, "--pkg", "gio-2.0", "--emit-only", missing)
    assert rejected.returncode == 1 and "must implement 'init'" in rejected.stderr, rejected.stderr
    if not hosted:
        return
    exe = directory / "native_dispatch"
    expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", exe, source))
    expect(run(exe), code=42)

    if run("pkg-config", "--exists", "gtk4").returncode:
        return
    klass = fixture(directory, "imported_override.vala", """
        class CustomWidget : Gtk.Widget {
            public override Gtk.SizeRequestMode get_request_mode () {
                return Gtk.SizeRequestMode.HEIGHT_FOR_WIDTH;
            }
        }
        extern int check_widget_vfunc (GLib.Type type);
        int main () { return check_widget_vfunc (typeof (CustomWidget)); }
    """)
    bridge = fixture(directory, "imported_override.c", """
        #include <gtk/gtk.h>
        int check_widget_vfunc (GType type) {
            GtkWidgetClass *klass = g_type_class_ref(type);
            GtkSizeRequestMode mode = klass->get_request_mode(NULL);
            g_type_class_unref(klass);
            return mode == GTK_SIZE_REQUEST_HEIGHT_FOR_WIDTH ? 42 : 1;
        }
    """)
    flags = shlex.split(run("pkg-config", "--cflags", "gtk4").stdout)
    obj = directory / "imported_override.o"
    expect(run("cc", "-c", *flags, "-o", obj, bridge))
    expect(run(CFABRIC, "--pkg", "gtk4", "-o", exe, klass, obj))
    expect(run(exe), code=42)


def test_nullable_values(directory, hosted):
    source = fixture(directory, "nullable_values.vala", """
        enum Choice { NONE, GOOD }
        struct Pair {
            public int x;
            public int y;
        }
        class BoxHolder {
            public int? value { get; set; }
        }
        int? box (int? n) { return n; }
        Pair? pair () {
            var value = Pair ();
            value.x = 40;
            value.y = 2;
            return value;
        }
        int consume (int n) { return n; }
        int main () {
            int? original = 38;
            int? copy = box (original);
            int? absent = null;
            bool? flag = true;
            double? ratio = 1.5;
            Choice? option = Choice.GOOD;
            var holder = new BoxHolder ();
            holder.value = 42;
            if (holder.value != 42 || option != Choice.GOOD || ratio != 1.5 ||
                copy != original || copy != 38) return 1;
            if (flag ?? false) { original = null; } else { return 2; }
            int? moved = (owned)copy;
            if (copy != null || original != absent || (absent ?? 4) != 4) return 3;
            Pair? first = pair ();
            Pair? second = first;
            second.x = 1;
            Pair payload = pair ();
            if (first.x != 40 || second.x != 1 || payload.y != 2) return 4;
            return consume (box (moved)) + (absent ?? 4);
        }
    """)
    profiles = ["posix"]
    if shutil.which("pkg-config") and run("pkg-config", "--exists", "glib-2.0", "gobject-2.0").returncode == 0:
        profiles.append("gobject")
    for profile in profiles:
        args = (CFABRIC, f"--profile={profile}")
        for options in ({}, {"CF_NO_OPT": "1"}):
            expect(run(*args, source, env={**os.environ, **options}), code=42)
        if profile == "gobject" and shutil.which("valac"):
            reference = directory / "nullable_reference"
            expect(run("valac", f"--profile={profile}", "-o", reference, source))
            expect(run(reference), code=42)
        if not hosted:
            continue
        bridge = fixture(directory, "nullable_bridge.c", """
            #include <stdlib.h>
            #ifdef POSIX_PROFILE
            #include <stdbool.h>
            typedef bool BoxBool;
            #else
            typedef int BoxBool;
            #endif
            int *roundtrip_box(const int *value, const BoxBool *enabled) {
                if (!value || !enabled || !*enabled) return NULL;
                int *result = malloc(sizeof(*result));
                if (result) *result = *value + 1;
                return result;
            }
        """)
        object_file = directory / "nullable_bridge.o"
        flags = ["-DPOSIX_PROFILE"] if profile == "posix" else []
        expect(run("cc", *flags, "-c", "-o", object_file, bridge))
        caller = fixture(directory, "nullable_caller.vala", """
            extern int? roundtrip_box (int? value, bool? enabled);
            int main () {
                var invalid = roundtrip_box (41, null);
                var valid = roundtrip_box (41, true);
                return invalid == null && valid != null ? (int)valid : 1;
            }
        """)
        exe = directory / "nullable_abi"
        expect(run(*args, "-o", exe, caller, object_file))
        expect(run(exe), code=42)


def test_native_sized_input(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gio-2.0").returncode:
        return
    destination = directory / "native_sized_input.txt"
    source = fixture(directory, "native_sized_input.vala", f"""
        int main () {{
            try {{
                var file = GLib.File.new_for_path ("{destination}");
                var stream = file.replace (null, false, GLib.FileCreateFlags.NONE, null);
                size_t written;
                string message = "abcλ42";
                if (!stream.write_all (message.data[3:], out written, null)) return 1;
                if (!stream.write_all ("!".data, null)) return 4;
                stream.close ();
                return written == 4 ? 42 : 2;
            }} catch (GLib.Error error) {{ return 3; }}
        }}
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    assert destination.read_text() == "λ42!"
    if hosted:
        executable = directory / "native_sized_input"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)
        assert destination.read_text() == "λ42!"


def test_generic_callbacks(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gio-2.0").returncode:
        return
    source = fixture(directory, "generic_callbacks.vala", """
        int main () {
            var cancellable = new GLib.Cancellable ();
            int called = 0;
            ulong handler = cancellable.connect ((sender) => {
                if (sender.is_cancelled ()) called += 20;
            });
            cancellable.cancel ();
            cancellable.disconnect (handler);
            ulong immediate = cancellable.connect (() => { called += 22; });
            return immediate == 0 ? called : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "generic_callbacks"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_thread_pool(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "thread_pool.vala", """
        private int order_seen;
        private int released;

        class WorkItem : GLib.Object {
            public int number;
            public WorkItem (int number) { this.number = number; }
            ~WorkItem () { released++; }
        }

        void consume (owned WorkItem item) {
            order_seen = order_seen * 10 + item.number;
        }

        void submit (int first, GLib.ThreadPool<WorkItem> pool, int second) throws GLib.ThreadError {
            pool.add (new WorkItem (first));
            pool.add (new WorkItem (second));
        }

        int main () {
            try {
                {
                    GLib.ThreadPool<WorkItem>? pool = null;
                    pool = new GLib.ThreadPool<WorkItem>.with_owned_data (consume, 1, false);
                    submit (4, pool, 2);
                }
                return released == 2 ? order_seen : 1;
            } catch (GLib.ThreadError error) { return 2; }
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "thread_pool"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_async(directory, hosted):
    if not shutil.which("valac") or not shutil.which("pkg-config"):
        return
    if run("pkg-config", "--exists", "gio-2.0").returncode:
        return
    aggregate = fixture(directory, "async_aggregates.vala", """
        delegate int Work (int value);
        Work adjustment () {
            int delta = 2;
            return (value) => value + delta;
        }
        async int[] compute (int[] values, Work work) {
            GLib.Idle.add (compute.callback);
            yield;
            int[] answer = {work (values[0]), values[1]};
            return answer;
        }
        async int main () {
            int[] result = yield compute ({20, 20}, adjustment ());
            return result[0] + result[1];
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", aggregate), code=42)
    if hosted:
        executable = directory / "async_aggregates"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, aggregate))
        expect(run(executable), code=42)
    resumes = fixture(directory, "async_resume_delegate.vala", """
        class Reader : GLib.Object {
            public async int read_value () {
                GLib.SourceFunc resume = this.read_value.callback;
                var source = new GLib.IdleSource ();
                source.set_callback (resume);
                source.attach (null);
                GLib.Idle.add (resume);
                yield;
                GLib.Timeout.add (1, read_value.callback);
                yield;
                return 42;
            }
        }
        async int main () { return yield new Reader ().read_value (); }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", resumes), code=42)
    if hosted:
        executable = directory / "async_resume_delegate"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, resumes))
        expect(run(executable), code=42)
    utf8_input = fixture(directory, "async_lines.txt", "λ\nsecond\n")
    native_outputs = fixture(directory, "native_async_outputs.vala", f"""
        async int main () {{
            try {{
                var file = GLib.File.new_for_path ("{utf8_input}");
                var stream = new GLib.DataInputStream (yield file.read_async ());
                size_t length;
                string? first = yield stream.read_line_utf8_async (0, null, out length);
                if (first != "λ" || length != 2) return 1;
                string? second = yield stream.read_line_utf8_async ();
                if (second != "second") return 2;
                return (yield stream.read_line_utf8_async (0, null, null)) == null ? 42 : 3;
            }} catch (GLib.Error error) {{ return 4; }}
        }}
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", native_outputs), code=42)
    if hosted:
        executable = directory / "native_async_outputs"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, native_outputs))
        expect(run(executable), code=42)
    async_private_receiver = fixture(directory, "async_private_receiver.vala", """
        class Reader : GLib.Object {
            private int answer = 42;
            public async int read_value () {
                int value = answer;
                GLib.Idle.add (read_value.callback);
                yield;
                return value;
            }
        }
        async int main () { return yield new Reader ().read_value (); }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    for options in ({}, {"CF_NO_OPT": "1"}):
        expect(run(*args, async_private_receiver, env={**os.environ, **options}), code=42)
    if hosted:
        executable = directory / "async_private_receiver"
        expect(run(*args, "-o", executable, async_private_receiver))
        expect(run(executable), code=42)
    nested_resume = fixture(directory, "nested_async_resume.vala", """
        class Reader : GLib.Object {
            public async int read_value () {
                int answer = 0;
                new GLib.Thread<void*> ("reader", () => {
                    answer = 42;
                    GLib.Idle.add (() => {
                        this.read_value.callback ();
                        return GLib.Source.REMOVE;
                    });
                    return null;
                });
                yield;
                return answer;
            }
        }
        async int main () { return yield new Reader ().read_value (); }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", nested_resume), code=42)
    if hosted:
        executable = directory / "nested_async_resume"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, nested_resume))
        expect(run(executable), code=42)
    implicit_async_receiver = fixture(directory, "implicit_async_receiver.vala", """
        class Reader : GLib.Object {
            private async int calculate () { return 42; }
            public void start () {
                calculate.begin ((sender, result) => {
                    answer = calculate.end (result);
                });
            }
        }
        private int answer;
        int main () {
            new Reader ().start ();
            while (answer == 0) GLib.MainContext.default ().iteration (true);
            return answer;
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", implicit_async_receiver), code=42)
    if hosted:
        executable = directory / "implicit_async_receiver"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, implicit_async_receiver))
        expect(run(executable), code=42)
    implicit_signal_receiver = fixture(directory, "implicit_signal_receiver.vala", """
        public class Emitter : GLib.Object {
            public signal void report (int value);
            public void schedule () {
                GLib.Idle.add (() => {
                    report (42);
                    return GLib.Source.REMOVE;
                });
            }
        }
        int main () {
            var source = new Emitter ();
            int reported = 0;
            source.report.connect ((value) => { reported = value; });
            source.schedule ();
            while (reported == 0) GLib.MainContext.default ().iteration (true);
            return reported;
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", implicit_signal_receiver), code=42)
    if hosted:
        executable = directory / "implicit_signal_receiver"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, implicit_signal_receiver))
        expect(run(executable), code=42)
    signal_resume = fixture(directory, "signal_resume.vala", """
        public class Emitter : GLib.Object {
            public signal void advance (int code);
        }
        async int receive (Emitter source) {
            GLib.SourceFunc resume = receive.callback;
            int value = 0;
            ulong handler = source.advance.connect ((code) => {
                value = code;
                resume ();
            });
            GLib.Idle.add (() => {
                source.advance (42);
                return GLib.Source.REMOVE;
            });
            yield;
            source.disconnect (handler);
            return value;
        }
        async int main () { return yield receive (new Emitter ()); }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", signal_resume), code=42)
    if hosted:
        executable = directory / "signal_resume"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, signal_resume))
        expect(run(executable), code=42)
    captured_arrays = fixture(directory, "captured_arrays.vala", """
        delegate void Update ();
        async void later (Update update) {
            GLib.Idle.add (later.callback);
            yield;
            update ();
        }
        Update updater (int[] borrowed) {
            return () => { borrowed[0] = 42; };
        }
        async string[] gather (string[] input) {
            string[] results = {};
            yield later (() => { results = input; results += "end"; });
            return results;
        }
        async int main () {
            int[] numbers = {1};
            Update set_number = updater (numbers);
            set_number ();
            if (numbers[0] != 42) return 1;
            string[] words = yield gather ({"begin"});
            if (words.length != 2 || words[0] != "begin" || words[1] != "end") return 2;
            int[,] matrix = new int[2, 3];
            Update set_corner = () => { matrix[1, 2] = 42; };
            set_corner ();
            return matrix.length[0] == 2 && matrix.length[1] == 3 ? matrix[1, 2] : 3;
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", captured_arrays), code=42)
    if hosted:
        executable = directory / "captured_arrays"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, captured_arrays))
        expect(run(executable), code=42)
    native_buffers = fixture(directory, "native_async_buffers.vala", """
        uint8[] payload () { return {97, 206, 187, 98}; }
        async int main () {
            try {
                GLib.FileIOStream stream;
                var file = GLib.File.new_tmp ("cfabric-native-async-XXXXXX", out stream);
                GLib.FileUtils.unlink (file.get_path ());
                size_t written;
                if (!(yield stream.output_stream.write_all_async (payload (), 0, null, out written)))
                    return 1;
                if (written != 4 || !(yield stream.output_stream.write_all_async (payload (), 0, null, null)))
                    return 2;
                stream.seek (0, GLib.SeekType.SET);
                uint8[] read = new uint8[4];
                size_t received;
                if (!(yield stream.input_stream.read_all_async (read, 0, null, out received)))
                    return 3;
                return received == 4 && read[1] == 206 && read[3] == 98 ? 42 : 4;
            } catch (GLib.Error error) { return 5; }
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", native_buffers), code=42)
    if hosted:
        executable = directory / "native_async_buffers"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, native_buffers))
        expect(run(executable), code=42)
    async_finally = fixture(directory, "async_finally.vala", """
        private int cleaned;
        async int deferred () {
            GLib.Idle.add (deferred.callback);
            yield;
            return 1;
        }
        async int finish (bool fail) throws GLib.Error {
            try {
                if (fail) throw new GLib.IOError.FAILED ("original");
                return 42;
            } finally {
                cleaned += yield deferred ();
            }
        }
        async int main () {
            try {
                int value = yield finish (false);
                if (value != 42 || cleaned != 1) return 1;
                yield finish (true);
                return 2;
            } catch (GLib.Error error) {
                return error.message == "original" && cleaned == 2 ? 42 : 3;
            }
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", async_finally), code=42)
    if hosted:
        executable = directory / "async_finally"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, async_finally))
        expect(run(executable), code=42)
    expressions = fixture(directory, "async_expressions.vala", """
        private int calls;
        string prefix () {
            calls++;
            return "%d".printf (20);
        }
        int combine (string first, int second) { return int.parse (first) + second; }
        async int deferred (int number) {
            GLib.Idle.add (deferred.callback);
            yield;
            return number;
        }
        async int main () {
            int result = combine (prefix (), yield deferred (20));
            foreach (int number in new int[] {1, 1})
                if ((yield deferred (number)) == 1) result++;
            return calls == 1 ? result : 2;
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", expressions), code=42)
    if hosted:
        executable = directory / "async_expressions"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, expressions))
        expect(run(executable), code=42)
    captures = fixture(directory, "async_captures.vala", """
        delegate int Next ();
        async int calculate (string initial, int value, int addend) {
            string text = initial;
            Next increment = () => {
                text += "!";
                return ++value;
            };
            increment ();
            GLib.Idle.add (calculate.callback);
            yield;
            return text == "answer!" ? increment () + addend : 1;
        }
        async int main () { return yield calculate ("answer", 20, 20); }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", captures), code=42)
    if hosted:
        executable = directory / "async_captures"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, captures))
        expect(run(executable), code=42)
    outputs = fixture(directory, "async_outputs.vala", """
        async int[] compute (int x, out string text, out int number) throws GLib.Error {
            GLib.Idle.add (compute.callback);
            yield;
            text = "answer";
            number = x;
            return {20, 2};
        }
        async int main () {
            try {
                string text = "before";
                int number;
                int[] result = yield compute (20, out text, out number);
                if (text != "answer" || result.length != 2) return 1;
                return number + result[0] + result[1];
            } catch (GLib.Error error) { return 2; }
        }
    """)
    expect(run(CFABRIC, "--pkg", "gio-2.0", outputs), code=42)
    if hosted:
        executable = directory / "async_outputs"
        expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", executable, outputs))
        expect(run(executable), code=42)
    present = fixture(directory, "async_present", "input")
    missing = directory / "async_missing"
    source = fixture(directory, "async.vala", f"""
        async int deferred_value () {{
            GLib.Idle.add (deferred_value.callback);
            yield;
            GLib.Timeout.add (1, deferred_value.callback);
            yield;
            return 40;
        }}
        async int read_value (string path) throws GLib.Error {{
            var file = GLib.File.new_for_path (path);
            var stream = yield file.read_async ();
            return stream != null ? 20 : 2;
        }}
        class AsyncReader : GLib.Object {{
            public int adjustment = 2;
            public async int total () {{
                AsyncTrace.marker++;
                try {{
                    int sum = yield read_value ("{present}");
                    for (int i = 0; i < 2; i++) {{
                        int value = yield read_value ("{present}");
                        sum += value;
                    }}
                    if (sum != 60) return 1;
                    return yield read_value ("{missing}");
                }} catch (GLib.IOError.NOT_FOUND error) {{
                    int recovered = yield deferred_value ();
                    return recovered + adjustment;
                }} catch {{
                    return 3;
                }} finally {{
                    AsyncTrace.marker++;
                }}
            }}
        }}
        class AsyncTrace {{
            public static int marker = 0;
        }}
        int main () {{
            var reader = new AsyncReader ();
            int answer = 0;
            reader.total.begin ((sender, result) => {{
                var owner = (AsyncReader)sender;
                answer = owner.total.end (result);
            }});
            if (answer != 0 || AsyncTrace.marker != 1) return 4;
            while (answer == 0) GLib.MainContext.default ().iteration (true);
            return AsyncTrace.marker == 2 ? answer : 5;
        }}
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    for options in ({}, {"CF_NO_OPT": "1"}):
        expect(run(*args, source, env={**os.environ, **options}), code=42)
    reference = directory / "async_reference"
    expect(run("valac", "--pkg", "gio-2.0", "-o", reference, source))
    expect(run(reference), code=42)
    if hosted:
        exe = directory / "async_hosted"
        expect(run(*args, "-o", exe, source))
        expect(run(exe), code=42)
        bridge = fixture(directory, "async_bridge.c", """
            #include <gio/gio.h>
            typedef struct { GMainLoop *loop; int result; } Computation;
            extern void compute_async(int n, GAsyncReadyCallback callback, gpointer data);
            extern int compute_finish(GAsyncResult *result, GError **error);
            static void finished(GObject *source, GAsyncResult *result, gpointer data) {
                Computation *computation = data;
                GError *error = NULL;
                computation->result = compute_finish(result, &error);
                if (error) {
                    computation->result = 1;
                    g_error_free(error);
                }
                g_main_loop_quit(computation->loop);
            }
            int run_computation(void) {
                Computation computation = {g_main_loop_new(NULL, FALSE), 0};
                compute_async(41, finished, &computation);
                if (computation.result == 0) g_main_loop_run(computation.loop);
                else computation.result = 2;
                g_main_loop_unref(computation.loop);
                return computation.result;
            }
        """)
        object_file = directory / "async_bridge.o"
        flags = shlex.split(run("pkg-config", "--cflags", "gio-2.0").stdout)
        expect(run("cc", *flags, "-c", "-o", object_file, bridge))
        caller = fixture(directory, "async_caller.vala", """
            extern int run_computation ();
            async int compute_async (int input) throws GLib.Error { return input + 1; }
            int main () { return run_computation (); }
        """)
        expect(run(*args, "-o", exe, caller, object_file))
        expect(run(exe), code=42)

    unassigned = fixture(directory, "async_unassigned.vala", """
        async int leaf () { return 42; }
        async int broken () {
            int value;
            int result = yield leaf ();
            return value + result;
        }
        void main () {}
    """)
    rejected = run(*args, "--emit-only", unassigned)
    assert rejected.returncode == 1 and "possibly unassigned" in rejected.stderr, rejected.stderr


def test_async_borrowed_compact(directory, hosted):
    source = fixture(directory, "async_borrowed_compact.vala", """
        async int append (StringBuilder builder) {
            Idle.add (append.callback);
            yield;
            builder.append ("ready");
            return (int) builder.len;
        }
        async int main () {
            var builder = new StringBuilder ("started");
            if ((yield append (builder)) != 12 || builder.str != "startedready") return 1;
            return (yield append (new StringBuilder ())) == 5 ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "async_borrowed_compact"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_checked_async(directory):
    source = """
        errordomain FrameError { FAILED }
        async int value (bool fail) throws FrameError {
            int[] data = {20, 22};
            unowned int[] view = data[0:1];
            int first = view[0];
            GLib.Idle.add (value.callback); yield;
            GLib.Idle.add (value.callback); yield;
            if (fail) throw new FrameError.FAILED ("failed");
            return first + data[1];
        }
        async int main () {
            try { int result = yield value (true); return 1; }
            catch (FrameError error) {}
            try { return yield value (false); }
            catch (FrameError error) { return 2; }
        }
    """
    good = fixture(directory, "checked_async.vala", source)
    borrow = fixture(directory, "checked_async_borrow.vala",
                     source.replace("first + data[1]", "view[0] + data[1]"))
    catch_use = fixture(directory, "checked_async_catch.vala", source.replace(
        "try { int result = yield value (true); return 1; }",
        "int[] data = {1}; unowned int[] view = data[:];\n"
        "try { int result = yield value (true); return 1; }").replace(
        "catch (FrameError error) {}", "catch (FrameError error) { int caught = view[0]; }"))
    bare_yield = fixture(directory, "checked_async_bare_yield.vala",
                         source.replace("GLib.Idle.add (value.callback); yield;", "yield;", 1))
    args = (CFABRIC, "--checked-views", "--pkg", "gio-2.0")
    for optimized in (True, False):
        env = {**os.environ, "G_DEBUG": "fatal-warnings"}
        if optimized:
            env.pop("CF_NO_OPT", None)
        else:
            env["CF_NO_OPT"] = "1"
        expect(run(*args, good, env=env), code=42)
        for path, error in ((borrow, "unowned view 'view' is live across yield"),
                            (catch_use, "unowned view 'view' is live across yield"),
                            (bare_yield, "checked yield requires a known async call")):
            result = run(*args, path, env=env)
            assert result.returncode == 1 and error in result.stderr, result
    result = run(*args, "--emit-only", "--netlist", good)
    expect(result)
    assert all(symbol in result.stderr for symbol in ("g_thread_self", "g_thread_ref", "g_thread_unref")), result


def test_checked_thread(directory):
    source = """
        int fill (int[] array) { array[0] = 42; return array[0]; }
        int main () {
            int[] array = {1};
            unowned int[] view = array[:];
            int before = view[0];
            int result = __checked_thread (fill, array);
            if (before == 1 && result == array[0]) return result;
            return 1;
        }
    """
    path = fixture(directory, "checked_thread.vala", source)
    held = fixture(directory, "checked_thread_held_view.vala", source.replace("result == array[0]", "result == view[0]"))
    capture = fixture(directory, "checked_thread_capture.vala", source.replace("(fill, array)", "(fill, view)"))
    args = (CFABRIC, "--checked-views", "--profile=gobject")
    for optimized in (True, False):
        env = dict(os.environ)
        if optimized:
            env.pop("CF_NO_OPT", None)
        else:
            env["CF_NO_OPT"] = "1"
        expect(run(*args, path, env=env), code=42)
        for bad, error in ((held, "conflicts with a live unowned view"),
                           (capture, "checked thread requires a local owned int array")):
            result = run(*args, bad, env=env)
            assert result.returncode == 1 and error in result.stderr, result
    result = run(*args, "--emit-only", "--netlist", path)
    expect(result)
    assert "g_thread_try_new" in result.stderr and "g_thread_join" in result.stderr, result


def test_owned_async_arrays(directory, hosted):
    source = fixture(directory, "owned_async_arrays.vala", """
        async int sum (owned int[] numbers) {
            GLib.Idle.add (sum.callback);
            yield;
            return numbers[0] + numbers[1];
        }
        async int main () {
            var ids = new GLib.Array<int> ();
            ids.append_val (20);
            ids.append_val (22);
            if (ids.length != 2) return 1;
            return yield sum (ids.data);
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "owned_async_arrays"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_async_gvalue(directory, hosted):
    if not hosted:
        return
    bridge = fixture(directory, "native_async_gvalue.c", """
        #include <gio/gio.h>

        static void release(gpointer data) {
            g_value_unset(data);
            g_free(data);
        }

        void read_value_async(GAsyncReadyCallback callback, gpointer data) {
            GTask *task = g_task_new(NULL, NULL, callback, data);
            GValue *value = g_new0(GValue, 1);
            g_value_init(value, G_TYPE_STRING);
            g_value_set_string(value, "value");
            g_task_set_task_data(task, value, release);
            g_task_return_boolean(task, TRUE);
            g_object_unref(task);
        }

        const GValue *read_value_finish(GAsyncResult *result, GError **error) {
            GTask *task = G_TASK(result);
            return g_task_propagate_boolean(task, error) ? g_task_get_task_data(task) : NULL;
        }
    """)
    fixture(directory, "native-async-gvalue.vapi", """
        [CCode (cname = "read_value_async")]
        public async unowned GLib.Value? read_value_async () throws GLib.Error;
    """)
    source = fixture(directory, "native_async_gvalue.vala", """
        async int main () {
            try {
                GLib.Value? value = yield read_value_async ();
                Idle.add (main.callback);
                yield;
                return value != null && value.get_string () == "value" ? 42 : 1;
            } catch (GLib.Error error) {
                return 2;
            }
        }
    """)
    flags = shlex.split(run("pkg-config", "--cflags", "gio-2.0").stdout)
    object_file = directory / "native_async_gvalue.o"
    executable = directory / "native_async_gvalue"
    expect(run("cc", "-c", *flags, "-o", object_file, bridge))
    expect(run(CFABRIC, "--pkg", "gobject-2.0", "--pkg", "gio-2.0", "--pkg", "native-async-gvalue",
               "--vapidir", directory, "-o", executable, source, object_file))
    expect(run(executable, env={**os.environ, "G_DEBUG": "fatal-warnings"}), code=42)


def test_native_async_strv(directory, hosted):
    if not hosted:
        return
    bridge = fixture(directory, "native_async_strv.c", """
        #include <gio/gio.h>

        static gboolean complete(gpointer data) {
            GTask *task = G_TASK(data);
            const char *const *values = g_task_get_task_data(task);
            int result = values && !g_strcmp0(values[0], "image/png") && !values[1] ? 42 : 1;
            g_task_return_int(task, result);
            g_object_unref(task);
            return G_SOURCE_REMOVE;
        }

        void read_types_async(const char *const *values, GAsyncReadyCallback callback, gpointer data) {
            GTask *task = g_task_new(NULL, NULL, callback, data);
            g_task_set_task_data(task, (gpointer) values, NULL);
            g_idle_add(complete, task);
        }

        int read_types_finish(GAsyncResult *result, GError **error) {
            return g_task_propagate_int(G_TASK(result), error);
        }
    """)
    fixture(directory, "native-async-strv.vapi", """
        [CCode (cname = "read_types_async")]
        public static async int read_types_async (
            [CCode (array_length = false, array_null_terminated = true)] string[] types) throws GLib.Error;
    """)
    source = fixture(directory, "native_async_strv.vala", """
        async int main () {
            string[] types = {"image/png", "text/plain"};
            try {
                return yield read_types_async (types[0:1]);
            } catch (GLib.Error error) {
                return 2;
            }
        }
    """)
    object_file = directory / "native_async_strv.o"
    executable = directory / "native_async_strv"
    flags = shlex.split(run("pkg-config", "--cflags", "gio-2.0").stdout)
    expect(run("cc", "-c", *flags, "-o", object_file, bridge))
    expect(run(CFABRIC, "--pkg", "gio-2.0", "--pkg", "native-async-strv", "--vapidir", directory,
               "-o", executable, source, object_file))
    expect(run(executable), code=42)


def test_dbus_proxy(directory, hosted):
    source = fixture(directory, "dbus_proxy.vala", """
        [DBus (name = "org.freedesktop.DBus")]
        private interface TestBus : Object {
            public abstract string[] list_names () throws GLib.Error;
        }
        int main () {
            try {
                var proxy = Bus.get_proxy_sync<TestBus> (BusType.SESSION,
                    "org.freedesktop.DBus", "/org/freedesktop/DBus");
                return (int) proxy.list_names ().length;
            } catch (GLib.Error error) {
                return 42;
            }
        }
    """)
    env = {**os.environ, "DBUS_SESSION_BUS_ADDRESS": f"unix:path={directory}/missing-bus"}
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "dbus_proxy"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_async_progress(directory, hosted):
    data = fixture(directory, "copy-source", "sample text")
    destination = directory / "copy-destination"
    source = fixture(directory, "native_async_progress.vala", f"""
        async int main () {{
            var from = File.new_for_path ("{data}");
            var to = File.new_for_path ("{destination}");
            try {{
                if (!(yield from.copy_async (to, FileCopyFlags.OVERWRITE))) return 1;
                int64 bytes = 0;
                bool copied = yield from.copy_async (to, FileCopyFlags.OVERWRITE,
                    Priority.DEFAULT, null, (current, total) => {{ bytes = current; }});
                return copied && bytes == 11 ? 42 : 2;
            }} catch (Error error) {{
                return 3;
            }}
        }}
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_async_progress"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_async_dispatch(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gio-2.0").returncode:
        return
    dispatch = fixture(directory, "async_dispatch.vala", """
        interface Fetcher : GLib.Object {
            public abstract async int get_number (int value);
        }
        abstract class Provider : GLib.Object, Fetcher {
            public abstract async int get_number (int value);
            public virtual async int adjust (int value) {
                GLib.Idle.add (adjust.callback);
                yield;
                return value + 1;
            }
        }
        class Supplier : Provider {
            public override async int get_number (int value) {
                return yield adjust (value);
            }
            public override async int adjust (int value) {
                int base_value = yield base.adjust (value);
                return base_value + 1;
            }
        }
        async int main (string[] args) {
            Provider provider = new Supplier ();
            Fetcher fetcher = provider;
            int first = yield provider.get_number (10);
            int second = yield fetcher.get_number (11);
            int third = yield provider.adjust (15);
            if (args.length != 2 || args[1] != "hello") return 3;
            return first + second + third;
        }
    """)
    begin_end = fixture(directory, "async_begin_end.vala", """
        errordomain DispatchError { FAILED }
        abstract class AsyncAction : GLib.Object {
            public abstract async int run (bool fail) throws DispatchError;
        }
        class ComputeAction : AsyncAction {
            public override async int run (bool fail) throws DispatchError {
                if (fail) throw new DispatchError.FAILED ("failed");
                return 42;
            }
        }
        int main () {
            AsyncAction action = new ComputeAction ();
            int result = 0;
            action.run.begin (true, (sender, completed) => {
                try { result = action.run.end (completed); }
                catch (DispatchError error) { result = error.message == "failed" ? 42 : 1; }
            });
            while (result == 0) GLib.MainContext.default ().iteration (true);
            return result;
        }
    """)
    void_main = fixture(directory, "async_void_main.vala", """
        async void main () {
            GLib.Idle.add (main.callback);
            yield;
            print ("complete\n");
        }
    """)
    for source, arguments, output, status in (
        (dispatch, ("hello",), "", 42), (begin_end, (), "", 42), (void_main, (), "complete\n", 0)
    ):
        args = (CFABRIC, "--pkg", "gio-2.0")
        for options in ({}, {"CF_NO_OPT": "1"}):
            env = {**os.environ, "G_DEBUG": "fatal-warnings", **options}
            expect(run(*args, source, "--", *arguments, env=env), output, code=status)
        if hosted:
            executable = directory / "async_dispatch"
            expect(run(*args, "-o", executable, source))
            expect(run(executable, *arguments), output, code=status)
        valac = shutil.which("valac")
        if valac:
            executable = directory / "async_dispatch_reference"
            result = run(valac, "--pkg", "gio-2.0", "-o", executable, source, cwd=directory)
            assert result.returncode == 0, result.stderr
            expect(run(executable, *arguments), output, code=status)

    bad = fixture(directory, "async_override_mismatch.vala", """
        abstract class AsyncAction : GLib.Object {
            public abstract async int run ();
        }
        class ComputeAction : AsyncAction {
            public override int run () { return 42; }
        }
    """)
    result = run(CFABRIC, "--pkg", "gio-2.0", "--emit-only", bad)
    assert result.returncode == 1 and "incompatible override" in result.stderr, result.stderr


def test_native_callbacks(directory, hosted):
    examples = ROOT / "examples/vala"
    valac = shutil.which("valac")
    pkg_config = shutil.which("pkg-config")
    has_glib = pkg_config and run(pkg_config, "--exists", "glib-2.0").returncode == 0
    if valac and has_glib:
        for options in ({}, {"CF_NO_OPT": "1"}):
            expect(run(CFABRIC, "--pkg", "glib-2.0", examples / "glib_callbacks.vala",
                       env={**os.environ, **options}), "42\n")
        reference = directory / "glib_callbacks_reference"
        expect(run(valac, "-o", reference, examples / "glib_callbacks.vala"))
        expect(run(reference), "42\n")
    if not hosted:
        return

    fixture(directory, "callback-abi.vapi", """
        namespace CallbackABI {
            [CCode (instance_pos = 1.5)]
            public delegate int Transform (int number, double scale);
            [CCode (instance_pos = 0)]
            public delegate int Leading (int number);
            [CCode (cname = "cb_borrow")]
            public int borrow ([CCode (pos = 2, delegate_target_pos = -1)] Transform transform,
                               [CCode (pos = 1)] int number);
            [CCode (cname = "cb_notified")]
            public void notified ([CCode (delegate_target_pos = 0.1)] owned Transform? transform);
            [CCode (cname = "cb_once")]
            public void once ([CCode (scope = "async")] Leading callback);
            [CCode (cname = "cb_fire")]
            public int fire (int value);
            [CCode (cname = "cb_fire_once")]
            public int fire_once (int value);
            [CCode (cname = "cb_clear")]
            public void clear ();
        }
    """)
    bridge = fixture(directory, "callback_abi.c", """
        #include <stdlib.h>
        typedef int (*Transform)(int, void *, double);
        typedef int (*Leading)(void *, int);
        typedef void (*Destroy)(void *);
        static Transform notified;
        static Leading once;
        static void *notified_data, *once_data;
        static Destroy destroy;

        int cb_borrow(int number, Transform value, void *data) {
            return value(number, data, 1.5) + value(number, data, 2.0);
        }
        void cb_clear(void) {
            Destroy previous = destroy;
            void *data = notified_data;
            notified = NULL;
            notified_data = NULL;
            destroy = NULL;
            if (previous) previous(data);
        }
        void cb_notified(void *data, Destroy release, Transform value) {
            if ((value == NULL) != (data == NULL) || (value == NULL) != (release == NULL)) abort();
            cb_clear();
            notified = value;
            notified_data = data;
            destroy = release;
        }
        void cb_once(Leading value, void *data) { once = value; once_data = data; }
        int cb_fire(int value) { return notified ? notified(value, notified_data, 2.0) : -1; }
        int cb_fire_once(int value) {
            Leading callback = once;
            void *data = once_data;
            once = NULL;
            once_data = NULL;
            return callback ? callback(data, value) : -1;
        }
    """)
    source = fixture(directory, "callback_abi.vala", """
        public class Tracker {
            public static int closed = 0;
            public int extra;
            public Tracker (int n) { extra = n; }
            public virtual int calculate (int n, double scale) { return 0; }
            public CallbackABI.Transform bound_through_lambda () {
                return (n, scale) => this.calculate (n, scale);
            }
            ~Tracker () { closed++; }
        }
        class DerivedTracker : Tracker {
            public DerivedTracker (int n) { base (n); }
            public override int calculate (int n, double scale) {
                return (int)(n * scale) + extra;
            }
        }
        struct Adjustment { public int value; }
        int plain (int n, double scale) { return (int)(n * scale); }
        void arm_once () {
            var tracker = new Tracker (40);
            CallbackABI.once (n => tracker.extra + n);
        }
        int main () {
            if (CallbackABI.borrow (plain, 10) != 35) return 1;
            CallbackABI.Transform? held = null;
            {
                Tracker tracker = new DerivedTracker (2);
                held = tracker.calculate;
                CallbackABI.Transform forwarded = tracker.bound_through_lambda ();
                if (forwarded (20, 2.0) != 42) return 2;
            }
            if (Tracker.closed != 0 || CallbackABI.borrow (held, 10) != 39) return 3;
            held = null;
            if (Tracker.closed != 1) return 4;
            arm_once ();
            if (Tracker.closed != 1 || CallbackABI.fire_once (2) != 42 ||
                CallbackABI.fire_once (2) != -1 || Tracker.closed != 2) return 5;

            var adjustment = Adjustment ();
            adjustment.value = 1;
            int calls = 0;
            string marker = "armed";
            {
                var tracker = new Tracker (0);
                CallbackABI.notified ((n, scale) => {
                    if (marker != "ready") return 0;
                    CallbackABI.clear ();
                    if (Tracker.closed != 2) return 0;
                    calls += adjustment.value + tracker.extra;
                    return (int)(n * scale) + calls;
                });
            }
            marker = "ready";
            adjustment.value = 2;
            if (CallbackABI.fire (20) != 42 || CallbackABI.fire (20) != -1 ||
                calls != 2 || Tracker.closed != 3) return 6;
            CallbackABI.notified (null);
            return 42;
        }
    """)
    object_file = directory / "callback_abi.o"
    expect(run("cc", "-c", "-o", object_file, bridge))
    args = (CFABRIC, "--profile=posix", "--pkg", "callback-abi", "--vapidir", directory)
    for options in ({}, {"CF_NO_OPT": "1"}):
        executable = directory / "callback_abi"
        expect(run(*args, "-o", executable, source, object_file, env={**os.environ, **options}))
        expect(run(executable), code=42)
    bridge = ROOT / "examples/c/vala/native_callbacks.c"
    source = examples / "native_callbacks.vala"
    expect(run("cc", "-c", "-o", object_file, bridge))
    executable = directory / "native_callbacks_example"
    expect(run(CFABRIC, "--profile=posix", "-o", executable, source, object_file))
    expect(run(executable), "40\n41\n42\n")
    if valac and has_glib:
        reference = directory / "native_callbacks_reference"
        expect(run(valac, "-d", directory, "-o", reference, source, bridge))
        expect(run(reference), "40\n41\n42\n")


def test_native_delegate_results(directory):
    if sys.platform not in ("darwin", "linux") or platform.machine().lower() not in (
            "arm64", "aarch64", "x86_64", "amd64"):
        return
    examples = ROOT / "examples"
    headers = examples / "c/vala"
    bridge = headers / "native_delegate_results.c"
    source = examples / "vala/native_delegate_results.vala"
    output = "native delegate results: 42\n"
    object_file = directory / "native_delegate_results.o"
    expect(run("cc", "-c", "-o", object_file, bridge))
    for options in ({}, {"CF_NO_OPT": "1"}):
        executable = directory / "native_delegate_results"
        expect(run(CFABRIC, "--profile=posix", "--vala-c-header=native_delegate_results.h", "-I", headers,
                   "-o", executable, source, object_file, env={**os.environ, **options}))
        expect(run(executable), output)

    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "glib-2.0").returncode:
        return
    if shutil.which("valac"):
        reference = directory / "native_delegate_results_reference"
        expect(run("valac", "--disable-warnings", "-X", "-w", "-X", "-I" + str(headers),
                   "-d", directory, "-o", reference, source, bridge))
        expect(run(reference), output)

    failing_bridge = fixture(directory, "failing_delegate_result.c", """
        #include <glib.h>
        #include "native_delegate_results.h"

        NativeTransform fail_transform(void **target, int value, GError **error,
                                       NativeTransformDestroy *destroy) {
            NativeTransform callback = make_transform(value, target, destroy);
            g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_FAILED, "failed");
            return callback;
        }
    """)
    failure = fixture(directory, "failing_delegate_result.vala", """
        [CCode (instance_pos = 1.5)]
        delegate int Transform (int number, double scale);
        [CCode (delegate_target_pos = 0.1, error_pos = 1.5, destroy_notify_pos = -1)]
        extern Transform fail_transform (int value) throws GLib.Error;
        extern int released_transforms ();
        int main () {
            try {
                fail_transform (2);
                return 1;
            } catch (GLib.Error error) {
                return error.message == "failed" && released_transforms () == 1 ? 42 : 2;
            }
        }
    """)
    failing_object = directory / "failing_delegate_result.o"
    flags = shlex.split(run(pkg_config, "--cflags", "glib-2.0").stdout)
    expect(run("cc", "-I", headers, *flags, "-c", "-o", failing_object, failing_bridge))
    executable = directory / "failing_delegate_result"
    expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, failure, object_file, failing_object))
    expect(run(executable), code=42)


def test_valac_borrowed_delegate_library(directory):
    valac = shutil.which("valac")
    pkg_config = shutil.which("pkg-config")
    if sys.platform not in ("darwin", "linux") or platform.machine().lower() not in (
            "arm64", "aarch64", "x86_64", "amd64"):
        return
    if not valac or not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    directory = directory / "foreign-borrow"
    directory.mkdir()
    examples = ROOT / "examples/vala"
    source = examples / "borrowed_delegate_library.vala"
    client = examples / "borrowed_delegate_client.vala"
    header = directory / "foreign_borrow.h"
    library = directory / ("libforeign-borrow.dylib" if sys.platform == "darwin" else "libforeign-borrow.so")
    expect(run(valac, "--library=foreign-borrow", "--vapi", directory / "foreign-borrow.vapi",
               "-H", header, "-C", "--basedir", examples, "-d", directory, source, cwd=directory))
    flags = shlex.split(run(pkg_config, "--cflags", "--libs", "gobject-2.0").stdout)
    shared = ("-dynamiclib",) if sys.platform == "darwin" else ("-shared", "-fPIC")
    expect(run("cc", *shared, "-I", directory, "-o", library,
               directory / "borrowed_delegate_library.c", *flags))
    executable = directory / "client"
    expect(run(CFABRIC, "--vapidir", directory, "--pkg", "foreign-borrow", "-o", executable,
               client, library, f"-Wl,-rpath,{directory}"))
    expect(run(executable), "borrowed delegate library: 42\n")


def test_native_virtual_results(directory):
    pkg_config = shutil.which("pkg-config")
    if sys.platform not in ("darwin", "linux") or platform.machine().lower() not in (
            "arm64", "aarch64", "x86_64", "amd64"):
        return
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    examples = ROOT / "examples"
    headers = examples / "c/vala"
    bindings = examples / "vala"
    flags = shlex.split(run(pkg_config, "--cflags", "gobject-2.0").stdout)
    valac = shutil.which("valac")
    for kind in ("delegate", "array"):
        stem = f"native_virtual_{kind}s"
        package = f"native-virtual-{kind}-demo"
        source = bindings / f"{stem}.vala"
        bridge = headers / f"{stem}.c"
        output = f"native virtual {kind}s: 42\n"
        object_file = directory / f"{stem}.o"
        executable = directory / stem
        expect(run("cc", "-c", "-o", object_file, bridge, *flags))
        for options in ({}, {"CF_NO_OPT": "1"}):
            expect(run(CFABRIC, "--pkg", "gobject-2.0", "--pkg", package, "--vapidir", bindings,
                       "-I", headers, "-o", executable, source, object_file, env={**os.environ, **options}))
            expect(run(executable), output)
        if valac:
            reference = directory / f"{stem}_reference"
            expect(run(valac, "--disable-warnings", "-X", "-w", "-D", "VALAC_WORKAROUND", "--pkg", package,
                       "--vapidir", bindings, "-X", "-I" + str(headers), "-d", directory,
                       "-o", reference, source, bridge))
            expect(run(reference), output)


def test_native_record_values(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not hosted or not pkg_config or run(pkg_config, "--exists", "glib-2.0").returncode:
        return
    examples = ROOT / "examples"
    headers = examples / "c/vala"
    bridge = headers / "native_record_values.c"
    bindings = examples / "vala"
    source = bindings / "native_record_values.vala"
    output = "native record values: 42 after\n"
    object_file = directory / "native_record_values.o"
    flags = shlex.split(run(pkg_config, "--cflags", "glib-2.0").stdout)
    expect(run("cc", "-c", *flags, "-o", object_file, bridge))
    for options in ({}, {"CF_NO_OPT": "1"}):
        executable = directory / "native_record_values"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "--pkg", "native-record-demo", "--vapidir", bindings,
                   "-o", executable, source, object_file, env={**os.environ, **options}))
        expect(run(executable), output)
    if shutil.which("valac"):
        reference = directory / "native_record_values_reference"
        expect(run("valac", "--disable-warnings", "-X", "-w", "-X", "-I" + str(headers),
                   "--pkg", "native-record-demo", "--vapidir", bindings,
                   "-d", directory, "-o", reference, source, bridge))
        expect(run(reference), output)


def test_native_struct_values(directory):
    if sys.platform not in ("darwin", "linux") or platform.machine().lower() not in (
            "arm64", "aarch64", "x86_64", "amd64", "riscv64"):
        return
    examples = ROOT / "examples"
    headers = examples / "c/vala"
    bindings = examples / "vala"
    source = bindings / "native_struct_values.vala"
    bridge = headers / "native_values.c"
    output = "native struct values: 42\n"
    object_file = directory / "native_struct_values_bridge.o"
    expect(run("cc", "-c", "-o", object_file, bridge))
    args = (CFABRIC, "--profile=posix", "--pkg", "native-values-demo", "--vapidir", bindings)
    without_bridge = run(*args, "--emit-only", source)
    expect(without_bridge, code=1)
    assert "a native struct passed by value requires its --vala-c-header bridge" in without_bridge.stderr
    for options in ({}, {"CF_NO_OPT": "1"}):
        executable = directory / "native_struct_values"
        expect(run(*args, "--vala-c-header=native_values.h", "-I", headers, "-o", executable,
                   source, object_file, env={**os.environ, **options}))
        expect(run(executable), output)
    if shutil.which("valac"):
        reference = directory / "native_struct_values_reference"
        expect(run("valac", "--disable-warnings", "--profile=posix", "--pkg", "native-values-demo",
                   "--vapidir", bindings, "-X", "-I" + str(headers), "-d", directory, "-o", reference, source, bridge))
        expect(run(reference), output)


def test_native_variadic_methods(directory):
    if sys.platform not in ("darwin", "linux") or platform.machine().lower() not in (
            "arm64", "aarch64", "x86_64", "amd64"):
        return
    examples = ROOT / "examples"
    headers = examples / "c/vala"
    bindings = examples / "vala"
    source = bindings / "native_variadic.vala"
    bridge = headers / "native_variadic.c"
    output = "native variadic: 42\n"
    object_file = directory / "native_variadic_bridge.o"
    expect(run("cc", "-c", "-o", object_file, bridge))
    for options in ({}, {"CF_NO_OPT": "1"}):
        executable = directory / "native_variadic"
        expect(run(CFABRIC, "--profile=posix", "--pkg", "native-variadic-demo", "--vapidir", bindings,
                   "-o", executable, source, object_file, env={**os.environ, **options}))
        expect(run(executable), output)
    if shutil.which("valac"):
        reference = directory / "native_variadic_reference"
        expect(run("valac", "--disable-warnings", "--profile=posix", "--pkg", "native-variadic-demo",
                   "--vapidir", bindings, "-X", "-I" + str(headers), "-d", directory, "-o", reference, source, bridge))
        expect(run(reference), output)

    invalid = fixture(directory, "invalid_va_start.vala", """
int main () {
    va_list args = va_list ();
    return args.arg<int> ();
}
""")
    result = run(CFABRIC, "--profile=posix", "--emit-only", invalid)
    expect(result, code=1)
    assert "va_list() requires a variadic method body" in result.stderr

    promoted = fixture(directory, "promoted_va_args.vala", """
int read_arguments (int initial, ...) {
    va_list args = va_list ();
    float fraction = args.arg<float> ();
    int8 small = args.arg<int8> ();
    return initial + (int) fraction + small;
}

int main () {
    return read_arguments (39, 2.5f, (int8) 1) == 42 ? 0 : 1;
}
""")
    expect(run(CFABRIC, "--profile=posix", promoted))


def test_managed_aggregates(directory, hosted):
    source = fixture(directory, "managed_aggregates.vala", """
        delegate int Mapper (int n);
        class Tracker {
            public static int closed = 0;
            public int plus (int a) { return 41 + a; }
            ~Tracker () { closed++; }
        }
        struct Inner {
            public Mapper? mapper;
            public int? count;
            public string title;
            public Tracker? owner;
        }
        struct Outer {
            public Inner child;
        }
        Outer make () {
            var value = Outer ();
            var tracker = new Tracker ();
            value.child.owner = tracker;
            value.child.mapper = tracker.plus;
            value.child.count = 42;
            value.child.title = "original";
            return value;
        }
        void change (ref Mapper? cb, out int? number) {
            cb = n => n + 40;
            number = 42;
        }
        void get (out Outer result) { result = make (); }
        void by_value (Outer copy) { copy.child.title = "changed"; copy.child.mapper = null; }
        int main () {
            int answer;
            {
                var original = make ();
                var copy = original;
                original = original;
                original.child.owner = null;
                original.child.mapper = null;
                original.child.title = "changed";
                by_value (copy);
                if (copy.child.mapper == null || copy.child.mapper (1) != 42 ||
                    copy.child.title != "original" || copy.child.count != 42 || Tracker.closed != 0) return 1;
                change (ref copy.child.mapper, out copy.child.count);
                if (copy.child.mapper (2) != 42 || copy.child.count != 42) return 2;
                copy.child.owner = null;
                if (Tracker.closed != 1) return 3;
                get (out copy);
                Outer? boxed = copy;
                copy.child.owner = null;
                copy.child.mapper = null;
                var restored = (Outer) boxed;
                if (restored.child.mapper (1) != 42 || restored.child.count != 42) return 4;
                answer = restored.child.count;
            }
            return Tracker.closed == 2 ? answer : 5;
        }
    """)
    profiles = ["posix"]
    if shutil.which("pkg-config") and run("pkg-config", "--exists", "glib-2.0", "gobject-2.0").returncode == 0:
        profiles.append("gobject")
    for profile in profiles:
        for options in ({}, {"CF_NO_OPT": "1"}):
            expect(run(CFABRIC, f"--profile={profile}", source, env={**os.environ, **options}), code=42)
    if "gobject" in profiles:
        failed = fixture(directory, "managed_failed_out.vala", """
            errordomain Problem { FAILED }
            class Holder {
                public static int destroyed = 0;
                ~Holder () { destroyed++; }
            }
            struct State { public Holder? owner; public int? number; }
            void replace (out State value, ref int? n) throws Problem {
                var state = State ();
                state.owner = new Holder ();
                state.number = 1;
                value = state;
                n = (n ?? 0) + 2;
                throw new Problem.FAILED ("failed");
            }
            int main () {
                var state = State ();
                state.number = 40;
                int? n = 40;
                try { replace (out state, ref n); return 1; }
                catch (Problem.FAILED error) {
                    if (state.number != 40 || n != 42 || Holder.destroyed != 1) return 2;
                }
                return (int)n;
            }
        """)
        expect(run(CFABRIC, failed), code=42)
    expect(run(CFABRIC, "--profile=posix", ROOT / "examples/vala/managed_structs.vala"), "40 42\n")
    if not hosted:
        return

    bridge = fixture(directory, "delegate_ref_out.c", """
        #include <stdlib.h>
        #include <stdbool.h>
        typedef int (*Mapper)(void *, int);
        typedef void (*Destroy)(void *);
        #ifdef POSIX_CALLBACKS
        typedef bool Truth;
        #else
        typedef int Truth;
        #endif
        typedef void (*Toggle)(Truth *, Truth *, void *);
        static int released;
        static int increment(void *data, int n) { return *(int *)data + n; }
        static void clear(void *data) { released++; free(data); }
        int count_drops(void) { return released; }
        void make_mapper(void **target, Mapper *result, int seed, Destroy *destroy) {
            int *data = malloc(sizeof(*data));
            *data = seed;
            *target = data;
            *result = increment;
            *destroy = clear;
        }
        void replace_mapper(Mapper *result, void **target, Destroy *destroy) {
            if (*result && (*result)(*target, 2) != 42) abort();
            if (*destroy) (*destroy)(*target);
            make_mapper(target, result, 40, destroy);
        }
        void keep_mapper(Mapper *result, void **target, Destroy *destroy) {}
        void do_update(void (*callback)(int *, int *, void *), void *target, int *number) {
            int output;
            callback(number, &output, target);
            *number += output;
        }
        void replace_boxes(int **value, int **previous) {
            *previous = *value;
            *value = malloc(sizeof(**value));
            **value = **previous + 2;
        }
        int check_toggle(Toggle callback, void *target) {
            #ifdef POSIX_CALLBACKS
            Truth value = true;
            #else
            Truth value = 256;
            #endif
            Truth previous = 0;
            callback(&value, &previous, target);
            return !value && previous == 1;
        }
        static void flip(Truth *value, Truth *previous, void *target) {
            *previous = *value;
            *value = !*value;
        }
        void get_toggle(Toggle *callback, void **target, Destroy *destroy) {
            *callback = flip;
            *target = NULL;
            *destroy = NULL;
        }
    """)
    source = fixture(directory, "delegate_ref_out.vala", """
        [CCode (instance_pos = 0)] delegate int Mapper (int n);
        delegate void Update (ref int n, out int result);
        delegate void Toggle (ref bool value, out bool previous);
        extern int count_drops ();
        extern void make_mapper (
            [CCode (delegate_target_pos = 0.1, destroy_notify_pos = 2.5)] out Mapper? result, int seed);
        extern void replace_mapper (ref Mapper? result);
        extern void keep_mapper (ref Mapper? result);
        extern void do_update (Update callback, ref int number);
        extern void replace_boxes (ref int? value, out int? previous);
        extern int check_toggle (Toggle toggle);
        extern void get_toggle (out Toggle toggle);
        class Updater {
            public void change (ref int n, out int result) { n++; result = n; }
        }
        int main () {
            Mapper? callback = n => n + 40;
            keep_mapper (ref callback);
            replace_mapper (ref callback);
            if (callback (2) != 42 || count_drops () != 0) return 1;
            make_mapper (out callback, 40);
            if (callback (2) != 42 || count_drops () != 1) return 2;
            callback = null;
            if (count_drops () != 2) return 3;
            int? boxed = 40;
            int? previous;
            replace_boxes (ref boxed, out previous);
            if (boxed != 42 || previous != 40) return 4;
            int x = 20;
            int offset = 1;
            do_update ((ref y, out result) => { y += offset; result = y; }, ref x);
            if (x != 42) return 5;
            var updater = new Updater ();
            x = 20;
            do_update (updater.change, ref x);
            if (x != 42) return 6;
            Update local = updater.change;
            int result;
            x = 41;
            local (ref x, out result);
            if (x != 42) return 7;
            if (check_toggle ((ref value, out old) => { old = value; value = !value; }) != 1) return 8;
            Toggle toggle;
            get_toggle (out toggle);
            bool flag = true;
            bool was_set;
            toggle (ref flag, out was_set);
            return !flag && was_set ? result : 9;
        }
    """)
    object_file = directory / "delegate_ref_out.o"
    for profile in profiles:
        flags = ["-DPOSIX_CALLBACKS"] if profile == "posix" else []
        expect(run("cc", *flags, "-c", "-o", object_file, bridge))
        executable = directory / "delegate_ref_out"
        for options in ({}, {"CF_NO_OPT": "1"}):
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source, object_file,
                       env={**os.environ, **options}))
            expect(run(executable), code=42)


def test_foreach_protocol(directory, hosted):
    source = fixture(directory, "foreach_protocol.vala", """
        class IterationItem {
            public static int destroyed = 0;
            public int value;
            public IterationItem (int value) { this.value = value; }
            ~IterationItem () { destroyed++; }
        }
        class ItemCursor {
            public static int destroyed = 0;
            int current;
            public bool next () { return ++current <= 4; }
            public IterationItem @get () { return new IterationItem (current); }
            ~ItemCursor () { destroyed++; }
        }
        class ItemSource {
            public static int factories = 0;
            public virtual ItemCursor iterator () { return new ItemCursor (); }
        }
        class CountingSource : ItemSource {
            public override ItemCursor iterator () {
                factories++;
                return base.iterator ();
            }
        }
        struct Counter {
            int current;
            public bool next () { return false; }
            public int @get () { return -1; }
            public int? next_value () {
                if (current == 4) return null;
                return current++;
            }
        }
        class NumberSource {
            public Counter iterator () { return Counter (); }
        }
        class IndexedSource {
            public uint size { get { return 2; } }
            public int @get (int index) { return 15 + index; }
            public ItemCursor iterator () { return new ItemCursor (); }
        }
        int first_item (ItemSource source) {
            foreach (var item in source) return item.value;
            return 0;
        }
        int main () {
            int sum = 0;
            ItemSource source = new CountingSource ();
            foreach (var item in source) {
                if (item.value == 2) continue;
                sum += item.value;
                if (item.value == 3) break;
            }
            if (IterationItem.destroyed != 3 || ItemCursor.destroyed != 1) return 1;
            int first = first_item (source);
            if (first != 1 || IterationItem.destroyed != 4 ||
                ItemCursor.destroyed != 2 || ItemSource.factories != 2) return 2;
            foreach (var number in new NumberSource ()) sum += (int)number;
            foreach (var number in new IndexedSource ()) sum += number;
            if (ItemCursor.destroyed != 2) return 3;
            return sum + first;
        }
    """)
    captures = fixture(directory, "foreach_captures.vala", """
        struct Counter {
            int current;
            public int? next_value () {
                if (current == 4) return null;
                return current++;
            }
        }
        class NumberSource {
            public Counter iterator () { return Counter (); }
        }
        delegate int ReadValue ();
        int main () {
            ReadValue? first = null;
            ReadValue? last = null;
            foreach (var number in new NumberSource ()) {
                if (number == 0) first = () => (int)number;
                last = () => (int)number;
            }
            if (first == null || last == null) return 1;
            return first () == 0 && last () == 3 ? 42 : 2;
        }
    """)
    for options in ({}, {"CF_NO_OPT": "1"}):
        expect(run(CFABRIC, "--profile=posix", source, env={**os.environ, **options}), code=42)
        expect(run(CFABRIC, "--profile=posix", captures, env={**os.environ, **options}), code=42)
    if hosted:
        executable = directory / "foreach_hosted"
        expect(run(CFABRIC, "--profile=posix", "-o", executable, source))
        expect(run(executable), code=42)
    expect(run(CFABRIC, "--profile=posix", ROOT / "examples/vala/iterators.vala"), "6\n")

    rejected = fixture(directory, "foreach_nonnullable.vala", """
        class Cursor {
            public int next_value () { return 0; }
            public bool next () { return false; }
            public int @get () { return 0; }
        }
        class Iterable {
            public Cursor iterator () { return new Cursor (); }
        }
        void main () { foreach (var value in new Iterable ()) {} }
    """)
    result = run(CFABRIC, "--profile=posix", "--emit-only", rejected)
    assert result.returncode == 1 and "next_value() must be" in result.stderr, result.stderr

    if shutil.which("pkg-config") and run("pkg-config", "--exists", "glib-2.0", "gobject-2.0").returncode == 0:
        expect(run(CFABRIC, source), code=42)
        if shutil.which("valac"):
            reference = directory / "foreach_reference"
            expect(run("valac", "--disable-warnings", "-o", reference, source, cwd=directory))
            expect(run(reference), code=42)
        failure = fixture(directory, "foreach_error.vala", """
            errordomain IterationError { FAILED }
            class Cursor {
                public static int destroyed = 0;
                public bool next () throws IterationError { throw new IterationError.FAILED ("failed"); }
                public int @get () { return 0; }
                ~Cursor () { destroyed++; }
            }
            class IterationSource {
                public Cursor iterator () { return new Cursor (); }
            }
            int main () {
                try {
                    foreach (var item in new IterationSource ()) return 1;
                    return 2;
                } catch (IterationError.FAILED error) {
                    return Cursor.destroyed == 1 ? 42 : 3;
                }
            }
        """)
        expect(run(CFABRIC, failure), code=42)

    if not hosted:
        return
    bindings = directory / "vala-iterator-bindings"
    bindings.mkdir()
    fixture(bindings, "loop-native.vapi", """
        namespace NativeLoop {
            [Compact]
            [CCode (cname = "CursorBase", free_function = "cursor_free")]
            public class CursorBase {
                [CCode (cname = "cursor_next")]
                public bool next ();
                [CCode (cname = "cursor_get")]
                public int @get ();
            }
            [Compact]
            [CCode (cname = "Cursor", free_function = "cursor_free")]
            public class Cursor : CursorBase {}
            [Compact]
            [CCode (cname = "Series", free_function = "series_free")]
            public class Series {
                [CCode (cname = "series_new")]
                public Series ();
                [CCode (cname = "series_iterator")]
                public Cursor iterator ();
            }
        }
    """)
    bridge = fixture(directory, "loop_native.c", """
        #include <stdlib.h>
        typedef struct { int length; } Series;
        typedef struct { int index, length; } Cursor;
        static int released;
        Series *series_new(void) {
            Series *series = malloc(sizeof(*series));
            series->length = 4;
            return series;
        }
        Cursor *series_iterator(Series *series) {
            Cursor *cursor = calloc(1, sizeof(*cursor));
            cursor->length = series->length;
            return cursor;
        }
        void series_free(Series *series) { free(series); }
        void cursor_free(Cursor *cursor) { released++; free(cursor); }
        int cursor_next(Cursor *cursor) { return ++cursor->index <= cursor->length; }
        int cursor_get(Cursor *cursor) { return 12 + cursor->index; }
        int cursor_released(void) { return released; }
    """)
    native = fixture(directory, "foreach_native.vala", """
        extern int cursor_released ();
        int main () {
            int result = 0;
            foreach (int value in new NativeLoop.Series ()) {
                result += value;
                if (value == 15) break;
            }
            return cursor_released () == 1 ? result : 2;
        }
    """)
    object_file = directory / "loop_native.o"
    executable = directory / "foreach_native"
    expect(run("cc", "-c", "-o", object_file, bridge))
    expect(run(CFABRIC, "--profile=posix", "--pkg", "loop-native", "--vapidir", bindings,
               "-o", executable, native, object_file))
    expect(run(executable), code=42)


def test_enum_gtypes(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "enum_gtypes.vala", """
        namespace Demo {
            public enum CompassPoint {
                UNKNOWN, NORTH_EAST = 10, NEXT, AGAIN = 10;
                public static CompassPoint next_point () { return NEXT; }
                public int code () {
                    switch (this) {
                    case NEXT: return (int) this;
                    default: return -1;
                    }
                }
            }
            [Flags] public enum AccessBits { READ, WRITE, EXECUTE }
            [CCode (cname = "CustomName", cprefix = "ALT_")]
            public enum Renamed { VALUE }
            [Flags] [CCode (has_type_id = false)]
            public enum Untyped { VALUE }
            public class Direction : GLib.Object {
                public CompassPoint direction { get; set; }
                public AccessBits access { get; set; }
                public signal CompassPoint check (CompassPoint input) { return input; }
            }
        }
        int main () {
            var direction = new Demo.Direction ();
            direction.direction = Demo.CompassPoint.next_point ();
            if (direction.direction.code () != 11 || Demo.CompassPoint.UNKNOWN.code () != -1) return 2;
            int integer_direction = direction.direction;
            direction.direction = integer_direction;
            direction.access = Demo.AccessBits.READ | Demo.AccessBits.WRITE;
            uint64 integer_access = direction.access;
            if (integer_access != 3 || integer_direction != Demo.CompassPoint.NEXT ||
                4294967296L <= Demo.CompassPoint.NEXT || Demo.CompassPoint.NEXT <= Demo.AccessBits.READ)
                return 3;
            print ("%s %s %s %s %d\n", typeof (Demo.CompassPoint).name (), typeof (Demo.AccessBits).name (),
                   typeof (Demo.Renamed).name (), typeof (Demo.Untyped).name (),
                   (int) direction.check (direction.direction));
            return (int) direction.direction + (int) direction.access == 14 ? 42 : 1;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expected = "DemoCompassPoint DemoAccessBits CustomName guint 11\n"
    expect(run(CFABRIC, source, env=env), expected, code=42)
    if hosted:
        bridge = fixture(directory, "enum_gtypes.c", """
            #include <glib-object.h>
            #include <string.h>

            GType demo_compass_point_get_type(void);
            GType demo_access_bits_get_type(void);
            GType demo_renamed_get_type(void);

            int verify_types(GObject *object) {
                GType compass = demo_compass_point_get_type();
                GType access = demo_access_bits_get_type();
                GType renamed = demo_renamed_get_type();
                if (!G_TYPE_IS_ENUM(compass) || !G_TYPE_IS_FLAGS(access) ||
                    !G_TYPE_IS_ENUM(renamed) || compass != demo_compass_point_get_type()) return 2;
                GEnumClass *enum_class = g_type_class_ref(compass);
                GFlagsClass *flags_class = g_type_class_ref(access);
                GEnumClass *alias_class = g_type_class_ref(renamed);
                GEnumValue *north = g_enum_get_value_by_nick(enum_class, "north-east");
                GEnumValue *again = g_enum_get_value_by_name(enum_class, "DEMO_COMPASS_POINT_AGAIN");
                GFlagsValue *write = g_flags_get_value_by_name(flags_class, "DEMO_ACCESS_BITS_WRITE");
                GEnumValue *alias = g_enum_get_value_by_name(alias_class, "ALT_VALUE");
                GObjectClass *object_class = G_OBJECT_GET_CLASS(object);
                GParamSpec *direction = g_object_class_find_property(object_class, "direction");
                GParamSpec *rights = g_object_class_find_property(object_class, "access");
                GSignalQuery signal;
                g_signal_query(g_signal_lookup("check", G_OBJECT_TYPE(object)), &signal);
                int ok = north && north->value == 10 && again && again->value == 10 &&
                         write && write->value == 2 && alias &&
                         direction && G_PARAM_SPEC_VALUE_TYPE(direction) == compass &&
                         rights && G_PARAM_SPEC_VALUE_TYPE(rights) == access &&
                         signal.return_type == compass && signal.n_params == 1 && signal.param_types[0] == compass;
                g_type_class_unref(alias_class);
                g_type_class_unref(flags_class);
                g_type_class_unref(enum_class);
                return ok ? 42 : 3;
            }
        """)
        probe = fixture(directory, "enum_gtypes_native.vala", source.read_text().replace(
            "int main () {", "extern int verify_types (Demo.Direction direction);\nint main () {").replace(
            "14 ? 42 : 1", "14 ? verify_types (direction) : 1"))
        executable = directory / "enum_gtypes"
        obj = directory / "enum_gtypes.o"
        flags = shlex.split(run(pkg_config, "--cflags", "gobject-2.0").stdout)
        expect(run("cc", "-c", "-o", obj, bridge, *flags))
        expect(run(CFABRIC, "-o", executable, probe, obj))
        expect(run(executable, env=env), expected, code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "enum_gtypes_reference"
        expect(run(valac, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), expected, code=42)


def test_signal_results(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    fields = fixture(directory, "signal_results.vala", """
        class SignalValue : GLib.Object {
            public static int released;
            ~SignalValue () { released++; }
        }
        class SignalOwner : GLib.Object {
            [Signal (detailed = true, run = "last")]
            public virtual signal int calculate (int n) { return n + 21; }
            public signal string describe () { return "hello"; }
            public signal SignalValue fresh () { return new SignalValue (); }
            public signal bool approved (bool yes) { return yes; }
            public signal float lerp (float n) { return n + 2.0f; }
            public signal void* identity (void* n) { return n; }
            public signal GLib.Type identify_type (GLib.Type type) { return type; }
            public int apply (string detail, int n) { return calculate[detail] (n); }
        }
        class DerivedSignalOwner : SignalOwner {
            public override int calculate (int n) { return base.calculate (n) + 1; }
        }
        int main () {
            var source = new DerivedSignalOwner ();
            string detail = "%s".printf ("sample");
            source.calculate[detail].connect_after ((n) => n * 2);
            source.calculate["other"].connect ((n) => { return n * 3; });
            if (source.calculate (20) != 42 || source.calculate["other"] (20) != 42 ||
                source.describe () != "hello" || !source.approved (true) ||
                source.approved (false) || source.lerp (3.0f) != 5.0f) return 1;
            int n = 1;
            void* ptr = &n;
            if (source.identity (ptr) != ptr || source.identify_type (typeof (string)) != typeof (string)) return 2;
            { var value = source.fresh (); if (value == null) return 3; }
            if (SignalValue.released != 1) return 4;
            return source.apply (detail, 21);
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(CFABRIC, fields, env=env), code=42)
    if hosted:
        executable = directory / "signal_results"
        expect(run(CFABRIC, "-o", executable, fields))
        expect(run(executable, env=env), code=42)
        bridge = fixture(directory, "check_signal.c", """
            #include <glib-object.h>
            int check_signal(GObject *object) {
                guint id = g_signal_lookup("calculate", G_OBJECT_TYPE(object));
                GSignalQuery query;
                g_signal_query(id, &query);
                if (!query.signal_id || !(query.signal_flags & G_SIGNAL_DETAILED) ||
                    query.return_type != G_TYPE_INT || query.n_params != 1 ||
                    query.param_types[0] != G_TYPE_INT) return 5;
                int result;
                g_signal_emit_by_name(object, "calculate::sample", 21, &result);
                return result;
            }
        """)
        probe = fixture(directory, "check_signal.vala", fields.read_text().replace(
            "int main () {", "extern int check_signal (SignalOwner object);\nint main () {").replace(
            "return source.apply (detail, 21);", "return check_signal (source);"))
        obj = directory / "check_signal.o"
        flags = shlex.split(run(pkg_config, "--cflags", "gobject-2.0").stdout)
        expect(run("cc", "-c", "-o", obj, bridge, *flags))
        expect(run(CFABRIC, "-o", executable, probe, obj))
        expect(run(executable, env=env), code=42)


def test_named_signal_handlers(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "named_signal_handlers.vala", """
        namespace Handlers {
            public static bool final_handler (GLib.Object sender, int number, bool active) {
                return active && sender is HandlerEmitter && number == 40;
            }
        }
        class HandlerEmitter : GLib.Object {
            public static int destroyed;
            public static int hits;
            [Signal (detailed = true)]
            public signal bool evaluated (int number, bool active);
            private bool record () { hits++; return false; }
            public void listen () { evaluated.connect (record); }
            ~HandlerEmitter () { destroyed++; }
        }
        class HandlerReceiver : GLib.Object {
            public static int hits;
            public static int destroyed;
            public virtual bool receive (int number) { return false; }
            ~HandlerReceiver () { destroyed++; }
        }
        class DerivedReceiver : HandlerReceiver {
            public override bool receive (int number) { hits += number; return true; }
        }
        int main () {
            {
                var emitter = new HandlerEmitter ();
                emitter.listen ();
                {
                    HandlerReceiver target = new DerivedReceiver ();
                    emitter.evaluated["sample"].connect (target.receive);
                    if (!emitter.evaluated["sample"] (20, true)) return 1;
                }
                if (emitter.evaluated["sample"] (20, true)) return 2;
                emitter.evaluated["sample"].connect_after ((Handlers.final_handler));
                if (!emitter.evaluated["sample"] (40, true)) return 3;
            }
            if (HandlerReceiver.destroyed != 1 || HandlerEmitter.destroyed != 1 ||
                HandlerEmitter.hits != 3) return 4;
            return HandlerReceiver.hits + 22;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(CFABRIC, source, env=env), code=42)
    if hosted:
        executable = directory / "named_signal_handlers"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_named_signal_handlers"
        expect(run(valac, "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)
    mismatch = fixture(directory, "invalid_signal_handler.vala", """
        class HandlerEmitter : GLib.Object { public signal void evaluated (int number); }
        void handler (string number) { }
        int main () {
            var emitter = new HandlerEmitter ();
            emitter.evaluated.connect (handler);
            return 0;
        }
    """)
    rejected = run(CFABRIC, mismatch)
    assert rejected.returncode and "method 'handler' does not match signal 'evaluated'" in rejected.stderr, rejected.stderr


def test_signal_disconnection(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "signal_disconnection.vala", """
        class DisconnectEmitter : GLib.Object {
            [Signal (detailed = true)]
            public signal void changed (int value);
            public signal void other (int value);
        }
        class DisconnectTarget : GLib.Object {
            public int total;
            public void record (int value) { total += value; }
        }
        int global_total;
        void record_global (int value) { global_total += value; }
        int main () {
            var emitter = new DisconnectEmitter ();
            var first = new DisconnectTarget ();
            var second = new DisconnectTarget ();
            emitter.changed.connect (first.record);
            emitter.changed["first"].connect (first.record);
            emitter.changed["second"].connect_after (first.record);
            emitter.changed["first"].connect (second.record);
            emitter.other.connect (first.record);
            emitter.changed["first"].connect (record_global);
            string detail = "%s".printf ("first");
            emitter.changed[detail].disconnect (first.record);
            emitter.changed["first"] (1);
            emitter.changed["second"] (2);
            emitter.changed.disconnect (first.record);
            emitter.changed.disconnect (first.record);
            emitter.changed["first"].disconnect (record_global);
            emitter.changed["second"] (4);
            emitter.changed["first"] (8);
            emitter.other (16);
            return first.total == 21 && second.total == 9 && global_total == 1 ? 42 : 1;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(CFABRIC, source, env=env), code=42)
    if hosted:
        executable = directory / "signal_disconnection"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_signal_disconnection"
        expect(run(valac, "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_native_nullable_signal_result(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gtk4").returncode:
        return
    source = fixture(directory, "native_nullable_signal_result.vala", """
        int main () {
            var drag = new Gtk.DragSource ();
            drag.prepare.connect ((x, y) => {
                if (x != 42) return null;
                GLib.Value value = "payload";
                return new Gdk.ContentProvider.for_value (value);
            });
            if (drag.prepare (0, 0) != null) return 1;
            return drag.prepare (42, 0) != null ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gtk4")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_nullable_signal_result"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_virtual_signal(directory, hosted):
    source = fixture(directory, "native_virtual_signal.vala", """
        class ReceiverApp : GLib.Application {
            public int seen;
            public ReceiverApp () {
                Object (application_id: "org.example.ReceiverApp", flags: ApplicationFlags.NON_UNIQUE | ApplicationFlags.HANDLES_OPEN);
            }
            protected override void open (File[] files, string hint) {
                if (files.length == 1 && files[0].get_basename () == "example.vcf") seen = 42;
            }
        }
        int main (string[] args) {
            var app = new ReceiverApp ();
            app.run (args);
            return app.seen;
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    example = directory / "example.vcf"
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, "--", example, env=env), code=42)
    if hosted:
        executable = directory / "native_virtual_signal"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, example, env=env), code=42)


def test_native_unwrapped_virtual(directory, hosted):
    source = fixture(directory, "native_unwrapped_virtual.vala", """
        class ConstructedObject : Object {
            public int seen;
            public override void constructed () {
                base.constructed ();
                seen += 21;
            }
        }
        const string MESSAGE = GLib.N_ ("constructed");
        int main () {
            var object = new ConstructedObject ();
            object.constructed ();
            return MESSAGE == "constructed" ? object.seen : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_unwrapped_virtual"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_boxed_signal(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "json-glib-1.0").returncode:
        return
    source = fixture(directory, "native_boxed_signal.vala", """
        class Relay : Object {
            public signal void data_received (Json.Array data);
        }
        int main () {
            var relay = new Relay ();
            int received = 0;
            relay.data_received.connect ((data) => { received = (int) data.get_int_element (0); });
            var array = new Json.Array ();
            array.add_int_element (42);
            relay.data_received (array);
            return received;
        }
    """)
    args = (CFABRIC, "--pkg", "json-glib-1.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_boxed_signal"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_signal_weakref(directory, hosted):
    source = fixture(directory, "native_signal_weakref.vala", """
        class Relay : Object {
            public signal int lookup ();
        }
        Relay listen (Object object) {
            var result = new Relay ();
            WeakRef target = WeakRef (object);
            result.lookup.connect ((sender) => {
                return target.get () != null ? 40 : 2;
            });
            return result;
        }
        int main () {
            var target = new Object ();
            var relay = listen (target);
            int before = relay.lookup ();
            target = null;
            return before + relay.lookup ();
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_signal_weakref"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_signal_connect_object(directory, hosted):
    source = fixture(directory, "native_signal_connect_object.vala", """
        class PulseSource : GLib.Object {
            public signal bool accept (int value);
        }
        class Target : GLib.Object {
            public int seen;
            public static bool receive (PulseSource source, int value, Target target) {
                target.seen += value;
                return target.seen == 42;
            }
            public static bool receive_swapped (Target target, int value, PulseSource source) {
                return receive (source, value, target);
            }
        }
        int main () {
            var source = new PulseSource ();
            Target? target = new Target ();
            ulong handler = Signal.connect_object (source, "accept",
                (Callback) Target.receive, target, (ConnectFlags) 0);
            if (handler == 0 || !source.accept (42) || target.seen != 42) return 1;
            target = null;
            if (SignalHandler.is_connected (source, handler)) return 2;
            var swapped = new Target ();
            GLib.Signal.connect_object (source, "accept", (GLib.Callback) Target.receive_swapped,
                                       swapped, ConnectFlags.SWAPPED | ConnectFlags.AFTER);
            return source.accept (42) && swapped.seen == 42 ? 42 : 3;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_signal_connect_object"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_signal_string_capture(directory, hosted):
    source = fixture(directory, "native_signal_string_capture.vala", """
        class Relay : Object {
            public signal int read ();
        }
        Relay connect () {
            Relay relay = new Relay ();
            string label = "draft".dup ();
            relay.read.connect (() => { return label.length == 9 ? 42 : 1; });
            label = "completed".dup ();
            return relay;
        }
        int main () { return connect ().read (); }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_signal_string_capture"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_signal_arrays(directory, hosted):
    source = fixture(directory, "native_signal_arrays.vala", """
        class Relay : GLib.Object {
            public signal void numbers (int[] samples, int offset);
            public signal void messages (string[] strings, uint token);
            public signal int first (int[] samples) { return samples[0]; }
            public int current;
            public void receive (string[] strings, uint token) {
                if (strings.length == 1 && strings[0] == "working") current += (int) token;
            }
        }
        int main () {
            var relay = new Relay ();
            relay.numbers.connect ((sender, samples, offset) => {
                if (samples.length == 2) sender.current = samples[0] + samples[1] + offset;
            });
            relay.messages.connect (relay.receive);
            relay.numbers ({5, 6}, 4);
            string[] text = {"working", "ignored"};
            relay.messages (text[0:1], 17);
            return relay.current + relay.first ({10, 99});
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_signal_arrays"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_notify(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "native_notify.vala", """
        class NotifySource : GLib.Object {
            public int observed_value { get; set; }
            public int other { get; set; }
            [CCode (notify = false)]
            public int silent { get; set; }
        }
        int main () {
            var source = new NotifySource ();
            GLib.Object instance = source;
            int emissions = 0;
            GLib.ParamSpec? observed = null;
            string detail = "%s".printf ("observed-value");
            instance.notify[detail].connect ((pspec) => {
                if (pspec.get_name () == "observed-value") {
                    observed = pspec;
                    emissions++;
                }
            });
            source.notify["other"].connect_after (() => { emissions += 10; });
            source.observed_value = 31;
            source.observed_value = 31;
            source.other = 1;
            source.notify_property ("observed-value");
            source.notify["silent"].connect (() => { emissions += 100; });
            source.silent = 1;
            return observed != null && observed.get_name () == "observed-value" ?
                   source.observed_value + emissions - 1 : 1;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    programs = [(source, ()), (source, ("--pkg", "gobject-2.0"))]
    valac = shutil.which("valac")
    if run(pkg_config, "--exists", "gio-2.0").returncode == 0:
        application = fixture(directory, "native_application_notify.vala", """
            int main () {
                var application = new GLib.Application ("example.test.start", 0);
                int seen = 0;
                application.notify["application-id"].connect ((spec) => {
                    if (spec.get_name () == "application-id") seen += 42;
                });
                application.set_application_id ("example.test.finish");
                return seen;
            }
        """)
        programs.append((application, ("--pkg", "gio-2.0")))
    for i, (program, flags) in enumerate(programs):
        expect(run(CFABRIC, *flags, program, env=env), code=42)
        if hosted:
            executable = directory / f"native_notify_{i}"
            expect(run(CFABRIC, *flags, "-o", executable, program))
            expect(run(executable, env=env), code=42)
        if valac and (not flags or program != source):
            executable = directory / f"reference_notify_{i}"
            expect(run(valac, *flags, "--directory", directory, "-o", executable, program, cwd=directory))
            expect(run(executable, env=env), code=42)


def test_class_fields(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    fields = fixture(directory, "class_fields.vala", """
        class ClassSeed : GLib.Object {
            public static int class_count;
            protected class int value = 2;
            private class int extra = 1;
            public virtual int reading () { return value + extra; }
            public void increase () { this.value++; }
            class construct {
                class_count++;
                value = 5;
            }
        }
        class ClassChild : ClassSeed {
            private class int bonus = 4;
            class construct { value += 5; }
            public override int reading () { return base.reading () + bonus; }
        }
        class ClassGrandchild : ClassChild {
            public virtual int more () { return reading (); }
        }
        class FundamentalClass {
            private class int fundamental;
            class construct { fundamental = 5; }
            public int reading () { return fundamental; }
        }
        int main () {
            var seed = new ClassSeed ();
            ClassSeed child = new ClassChild ();
            var grandchild = new ClassGrandchild ();
            child.increase ();
            var another = new ClassChild ();
            var fundamental = new FundamentalClass ();
            if (seed.reading () != 3 || child.reading () != 16 || another.reading () != 16 ||
                grandchild.more () != 15 || ClassSeed.class_count != 3) return 1;
            return child.reading () + another.reading () + seed.reading () +
                   fundamental.reading () + 2;
        }
    """)
    managed = fixture(directory, "class_field_ownership.vala", """
        class ClassState : GLib.Object {
            public class string greeting = "base";
            public class GLib.Object item = new GLib.Object ();
            public string say () { return greeting; }
        }
        class ClassDerivedState : ClassState {
            class construct { greeting = "child"; item = new GLib.Object (); }
        }
        int main () {
            var first = new ClassState ();
            var second = new ClassDerivedState ();
            return first.say () == "base" && second.say () == "child" &&
                   first.item != second.item ? 42 : 1;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    for source in (fields, managed):
        expect(run(CFABRIC, source, env=env), code=42)
        if hosted:
            executable = directory / "class_fields"
            expect(run(CFABRIC, "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_class_fields"
        expect(run(valac, "--directory", directory, "-o", executable, fields, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_class_methods(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    classes = """
        class ClassReader : GLib.Object {
            protected class int state = 2;
            public class int read (int delta)
                requires (delta >= -2)
                ensures (result == state + delta)
            {
                return state + delta;
            }
            public class int doubled (int delta) { return read (delta) * 2; }
            public int through_instance (int delta) { return read (delta); }
            class construct { state = read (3); }
        }
        class DerivedReader : ClassReader {
            class construct { state = read (8); }
        }
    """
    source = fixture(directory, "class_methods.vala", classes + """
        int main () {
            var sample = new ClassReader ();
            ClassReader derived = new DerivedReader ();
            return sample.read (3) + derived.doubled (0) + derived.through_instance (-2);
        }
    """)
    bound = fixture(directory, "bound_class_method.vala", classes + """
        delegate int Reader (int delta);
        int main () {
            ClassReader derived = new DerivedReader ();
            Reader bound = derived.read;
            return bound (29);
        }
    """)
    for program in (source, bound):
        expect(run(CFABRIC, program), code=42)
        if hosted:
            executable = directory / program.stem
            expect(run(CFABRIC, "-o", executable, program))
            expect(run(executable), code=42)
    invalid = fixture(directory, "class_method_this.vala", """
        class ClassReader : GLib.Object {
            public class ClassReader read () { return this; }
        }
        int main () { return 0; }
    """)
    rejected = run(CFABRIC, invalid)
    assert rejected.returncode and "'this' used outside an instance method" in rejected.stderr, rejected.stderr
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_class_methods"
        expect(run(valac, "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable), code=42)


def test_class_properties(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "class_properties.vala", """
        class PropertyBase : GLib.Object {
            public class int count { get; set; default = 10; }
            public class string label { get; set; default = "base"; }
            public class string name { get { return label; } }
            public class int custom { get { return count + 1; } set { count = value - 1; } }
            public class int base_count () { return PropertyBase.count; }
        }
        class PropertyDerived : PropertyBase {
            class construct { count += 5; label = "child"; }
        }
        int main () {
            PropertyBase.custom += 4;
            var original = new PropertyBase ();
            PropertyBase derived = new PropertyDerived ();
            if (derived.count != 19 || derived.base_count () != 14 ||
                original.name != "base" || derived.name != "child") return 1;
            derived.count = 42;
            return derived.custom == 43 && original.count == 14 ? 42 : 2;
        }
    """)
    reference = fixture(directory, "class_property_custom.vala", """
        class CustomProperty : GLib.Object {
            private static int backing;
            public class int number {
                get { return backing + 1; }
                set { backing = value - 1; }
            }
        }
        int main () {
            CustomProperty.number = 40;
            var instance = new CustomProperty ();
            instance.number += 2;
            return CustomProperty.number;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    for program in (source, reference):
        expect(run(CFABRIC, program, env=env), code=42)
        if hosted:
            executable = directory / program.stem
            expect(run(CFABRIC, "-o", executable, program))
            expect(run(executable, env=env), code=42)
    invalid = fixture(directory, "class_property_private_setter.vala", """
        class RestrictedProperty : GLib.Object {
            public class int number { get; private set; }
        }
        int main () { RestrictedProperty.number = 2; return 0; }
    """)
    rejected = run(CFABRIC, invalid)
    assert rejected.returncode and "property 'number' setter is inaccessible" in rejected.stderr, rejected.stderr
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_class_properties"
        expect(run(valac, "--disable-warnings", "--directory", directory, "-o", executable, reference, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_cli_help(enabled):
    general = run(CFABRIC, "--help")
    expect(general)
    assert "--pkg" in general.stderr, general.stderr
    flags = ("--profile=", "--vapidir", "--checked-views", "--header", "--vapi <",
             "--gir", "--library")
    assert all(flag not in general.stderr for flag in flags), general.stderr
    vala = run(CFABRIC, "--help-vala")
    if enabled:
        assert "--help-vala" in general.stderr, general.stderr
        expect(vala)
        assert all(flag in vala.stderr for flag in flags), vala.stderr
    else:
        assert "--help-vala" not in general.stderr, general.stderr
        assert vala.returncode != 0 and "CFabric Vala options" not in vala.stderr, vala.stderr


def test_generic_classes(directory, hosted):
    source = fixture(directory, "generic_classes.vala", """
        class TrackedItem : Object {
            public static int destroyed;
            ~TrackedItem () { destroyed++; }
        }
        class ValueBox<T> : Object {
            private T value;
            private Type construction_type;
            construct { construction_type = typeof (T); }
            public ValueBox (T value) { this.value = value; }
            public T read () { T result = value; return result; }
            public unowned T peek () { return value; }
            public void write (T value) { this.value = value; }
            public Type item_type () { return construction_type; }
            public ValueBox<T> duplicate () { return new ValueBox<T> (value); }
        }
        ValueBox<TrackedItem> make () {
            var item = new TrackedItem ();
            return new ValueBox<TrackedItem> (item);
        }
        void main () {
            var text = new ValueBox<string> ("hello");
            assert (text.read () == "hello");
            text.write ("goodbye");
            assert (text.read () == "goodbye");
            assert (text.item_type () == typeof (string));
            string saved = new ValueBox<string> ("borrowed").peek ();
            assert (saved == "borrowed");
            ValueBox<ValueBox<string>> nested = new ValueBox<ValueBox<string>> (text.duplicate ());
            assert (nested.read ().read () == "goodbye");
            assert ((32 >> 2) == 8);
            var number = new ValueBox<int> (-42);
            assert (number.read () == -42);
            assert (number.item_type () == typeof (int));
            assert (text.get_type () == number.get_type ());
            {
                var box = make ();
                assert (TrackedItem.destroyed == 0);
                var item = box.read ();
                box.write (new TrackedItem ());
                assert (item != box.read ());
                assert (TrackedItem.destroyed == 0);
            }
            assert (TrackedItem.destroyed == 2);
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source))
    if hosted:
        executable = directory / "generic_classes"
        expect(run(*args, "-o", executable, source))
        expect(run(executable))
    valac = shutil.which("valac")
    if valac:
        reference = directory / "generic_classes_reference"
        expect(run(valac, "-o", reference, source))
        expect(run(reference))
    bad = fixture(directory, "generic_mismatch.vala", """
        class ValueBox<T> : Object {}
        void main () {
            ValueBox<int> value = new ValueBox<string> ();
        }
    """)
    assert "incompatible types" in run(*args, bad).stderr
    if valac:
        assert run(valac, "-C", "-d", directory, bad).returncode != 0


def test_generic_inheritance(directory, hosted):
    source = fixture(directory, "generic_inheritance.vala", """
        class TrackedItem : Object {
            public static int destroyed;
            ~TrackedItem () { destroyed++; }
        }
        class ValueBox<T> : Object {
            protected T entry;
            public ValueBox (T value) { entry = value; }
            public T read () { return entry; }
            public T value { owned get { return entry; } }
            public Type item_type () { return typeof (T); }
        }
        class StringBox : ValueBox<string> {
            public StringBox (string value) { base (value); }
            public string read_twice () { return base.read () + entry; }
        }
        class ForwardBox<U> : ValueBox<U> {
            public ForwardBox (U value) { base (value); }
            public U read_again () { return base.read (); }
        }
        class ForwardedStringBox : ForwardBox<string> {
            public ForwardedStringBox (string value) { base (value); }
        }
        class DefaultBox<T> : Object {
            public Type item_type () { return typeof (T); }
        }
        class DefaultForwardBox<U> : DefaultBox<U> {}
        class DefaultStringBox : DefaultForwardBox<string> {}
        ValueBox<TrackedItem> make () {
            return new ForwardBox<TrackedItem> (new TrackedItem ());
        }
        void main () {
            var direct = new StringBox ("plain");
            ValueBox<string> typed = direct;
            assert (typed.read () == "plain" && direct.read_twice () == "plainplain");
            assert (direct.value == "plain");
            var forwarded = new ForwardedStringBox ("forwarded");
            assert (forwarded.read () == "forwarded" && forwarded.read_again () == "forwarded");
            assert (forwarded.item_type () == typeof (string));
            assert (new DefaultStringBox ().item_type () == typeof (string));
            assert (new DefaultForwardBox<int> ().item_type () == typeof (int));
            {
                var box = make ();
                assert (box.read () != null && TrackedItem.destroyed == 0);
            }
            assert (TrackedItem.destroyed == 1);
        }
    """)
    expect(run(CFABRIC, source))
    if hosted:
        executable = directory / "generic_inheritance"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable))
    valac = shutil.which("valac")
    if valac:
        reference = directory / "generic_inheritance_reference"
        expect(run(valac, "-o", reference, source))
        expect(run(reference))
    bad = fixture(directory, "generic_base_mismatch.vala", """
        class ValueBox<T> : Object {}
        class StringBox : ValueBox<string> {}
        void main () { ValueBox<int> box = new StringBox (); }
    """)
    assert "incompatible types" in run(CFABRIC, bad).stderr
    if valac:
        assert run(valac, "-C", "-d", directory, bad).returncode != 0


def test_generic_overrides(directory, hosted):
    source = fixture(directory, "generic_overrides.vala", """
        abstract class ValueBox<T> : Object {
            public abstract T map (T input);
            public virtual T choose (int a, int b, int c, int d, int e, int f, int g, T value, int addend) {
                return value;
            }
        }
        interface NumberMap : Object {
            public abstract int map (int input);
        }
        class NumberBox : ValueBox<int>, NumberMap {
            public override int map (int input) { return input + 1; }
            public override int choose (int a, int b, int c, int d, int e, int f, int g, int value, int addend) {
                return value + addend + a + g;
            }
        }
        class MoreNumbers : NumberBox {
            public override int map (int input) { return base.map (input) - 2; }
        }
        class TextBox : ValueBox<string> {
            public override string map (string input) { return input + "!"; }
        }
        class ForwardBox<U> : ValueBox<U> {
            public override U map (U input) { return input; }
        }
        class TrackedItem : Object {
            public static int destroyed;
            ~TrackedItem () { destroyed++; }
        }
        class ObjectBox : ValueBox<TrackedItem> {
            public override TrackedItem map (TrackedItem item) { return item; }
        }
        void main () {
            var concrete = new MoreNumbers ();
            ValueBox<int> number = concrete;
            NumberMap iface = new NumberBox ();
            assert (number.map (-41) == -42);
            assert (concrete.map (43) == 42);
            assert (iface.map (-41) == -40);
            #if !REFERENCE_STACK_ABI
            assert (number.choose (1, 2, 3, 4, 5, 6, 7, -50, 9) == -33);
            assert (concrete.choose (1, 2, 3, 4, 5, 6, 7, -50, 9) == -33);
            #endif

            var concrete_text = new TextBox ();
            ValueBox<string> text = concrete_text;
            assert (text.map ("hello") == "hello!" && concrete_text.map ("bye") == "bye!");
            ValueBox<string> forwarded = new ForwardBox<string> ();
            assert (forwarded.map ("forwarded") == "forwarded");

            var objects = new ObjectBox ();
            ValueBox<TrackedItem> polymorphic = objects;
            {
                var item = new TrackedItem ();
                var same = polymorphic.map (item);
                assert (same == objects.map (item) && TrackedItem.destroyed == 0);
            }
            assert (TrackedItem.destroyed == 1);
        }
    """)
    expect(run(CFABRIC, source))
    if hosted:
        executable = directory / "generic_overrides"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable))
    valac = shutil.which("valac")
    if valac:
        reference = directory / "generic_overrides_reference"
        # valac 0.56.19 casts the slot to an incompatible C signature. On
        # Darwin ARM64 the next stack argument then lands at a different offset.
        flags = ("-D", "REFERENCE_STACK_ABI") if sys.platform == "darwin" and platform.machine() == "arm64" else ()
        expect(run(valac, "--disable-warnings", *flags, "-o", reference, source, cwd=directory))
        expect(run(reference))
    bad = fixture(directory, "generic_override_mismatch.vala", """
        abstract class ValueBox<T> : Object {
            public abstract T map (T input);
        }
        class NumberBox : ValueBox<int> {
            public override int map (string input) { return 0; }
        }
        void main () {}
    """)
    assert "incompatible override" in run(CFABRIC, bad).stderr
    if valac:
        assert run(valac, "-C", "-d", directory, bad).returncode != 0


def test_generic_interfaces(directory, hosted):
    source = fixture(directory, "generic_interfaces.vala", """
        interface Reader<T> : Object {
            public abstract T read ();
            public abstract T roundtrip (T value);
        }
        interface FilteredReader<T> : Reader<T> {}
        class TextReader : Object, Reader<string> {
            public string read () { return "hello"; }
            public string roundtrip (string value) { return value; }
        }
        class ForwardReader<U> : Object, Reader<U> {
            private U value;
            public ForwardReader (U value) { this.value = value; }
            public U read () { return value; }
            public U roundtrip (U value) { return value; }
        }
        class NumberReader : Object, Reader<int>, FilteredReader<int> {
            public int read () { return 42; }
            public virtual int roundtrip (int value) { return value + 1; }
        }
        class TrackedItem : Object {
            public static int destroyed;
            ~TrackedItem () { destroyed++; }
        }
        Reader<TrackedItem> make () {
            return new ForwardReader<TrackedItem> (new TrackedItem ());
        }
        void main () {
            Reader<string> text = new TextReader ();
            Reader<int> forwarded = new ForwardReader<int> (42);
            FilteredReader<int> filtered = new NumberReader ();
            Reader<int> numbers = filtered;
            assert (text.read () == "hello");
            assert (text.roundtrip ("world") == "world");
            assert (forwarded.read () == 42);
            assert (filtered.read () == 42);
            assert (numbers.roundtrip (-43) == -42);
            assert (typeof (Reader<int>) == typeof (Reader<string>));
            {
                var reader = make ();
                var item = reader.read ();
                assert (item == reader.roundtrip (item) && TrackedItem.destroyed == 0);
            }
            assert (TrackedItem.destroyed == 1);
        }
    """)
    expect(run(CFABRIC, source))
    if hosted:
        executable = directory / "generic_interfaces"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable))
    valac = shutil.which("valac")
    if valac:
        reference = directory / "generic_interfaces_reference"
        expect(run(valac, "--disable-warnings", "-o", reference, source, cwd=directory))
        expect(run(reference))
    bad = fixture(directory, "generic_interface_mismatch.vala", """
        interface Reader<T> : Object {
            public abstract T read ();
        }
        class TextReader : Object, Reader<int> {
            public string read () { return "wrong"; }
        }
        void main () {}
    """)
    result = run(CFABRIC, bad)
    assert result.returncode == 1 and "incompatible implementation" in result.stderr, result
    if valac:
        assert run(valac, "-C", "-d", directory, bad).returncode != 0


def test_generic_interface_accessors(directory, hosted):
    source = fixture(directory, "generic_interface_accessors.vala", """
        [GenericAccessors]
        interface Reader<T, U> : Object {
            public abstract T read (U input);
            public virtual T duplicate (T value) { T copy = value; return copy; }
            public Type item_type () { return typeof (T); }
            public Type input_type () { return typeof (U); }
        }
        class TextReader : Object, Reader<string, string> {
            public string read (string value) { return value + "!"; }
        }
        class ForwardReader<A, B> : Object, Reader<B, A> {
            private B value;
            public ForwardReader (B value) { this.value = value; }
            public B read (A input) { return value; }
        }
        class TrackedItem : Object {
            public static int destroyed;
            ~TrackedItem () { destroyed++; }
        }
        TrackedItem make_copy () {
            Reader<TrackedItem, string> box = new ForwardReader<string, TrackedItem> (new TrackedItem ());
            assert (box.item_type () == typeof (TrackedItem) && box.input_type () == typeof (string));
            return box.duplicate (box.read ("ignored"));
        }
        void main () {
            Reader<string, string> text = new TextReader ();
            string? value = text.read ("hello");
            string copied = text.duplicate (value);
            value = null;
            assert (copied == "hello!");
            assert (text.item_type () == typeof (string) && text.input_type () == typeof (string));
            Reader<int, string> number = new ForwardReader<string, int> (-42);
            assert (number.item_type () == typeof (int));
            assert (number.duplicate (number.read ("ignored")) == -42);
            {
                var item = make_copy ();
                assert (item != null && TrackedItem.destroyed == 0);
            }
            assert (TrackedItem.destroyed == 1);
        }
    """)
    expect(run(CFABRIC, source))
    if hosted:
        executable = directory / "generic_interface_accessors"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable))
    valac = shutil.which("valac")
    if valac:
        reference = directory / "generic_interface_accessors_reference"
        expect(run(valac, "--disable-warnings", "-o", reference, source, cwd=directory))
        expect(run(reference))
    bad = fixture(directory, "generic_interface_missing_accessors.vala", """
        interface Reader<T> : Object {
            public Type item_type () { return typeof (T); }
        }
        void main () {}
    """)
    result = run(CFABRIC, bad)
    assert result.returncode == 1 and "type metadata requires GenericAccessors" in result.stderr, result
    if valac:
        assert run(valac, "-C", "-d", directory, bad).returncode != 0


def test_public_generic_classes(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not hosted or not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    directory = directory / "public-generics"
    directory.mkdir()
    library = directory / ("libcfbox.dylib" if sys.platform == "darwin" else "libcfbox.so")
    header = directory / "cfbox.h"
    gir = directory / "CfBox-1.0.gir"
    source = fixture(directory, "box.vala", """
        namespace CfBox {
            public class ValueBox<T> : GLib.Object {
                private T value;
                public ValueBox (T value) { this.value = value; }
                public T read () { return value; }
                public void write (T value) { this.value = value; }
                public virtual T transform (T input) { return input; }
            }
            public class TextBox : ValueBox<string> {
                public TextBox (string value) { base (value); }
                public override string transform (string input) { return input + "!"; }
            }
            public class ForwardBox<U> : ValueBox<U> {
                public ForwardBox (U value) { base (value); }
            }
            public class NumberBox : ValueBox<int> {
                public NumberBox (int value) { base (value); }
                public override int transform (int input) { return input + 1; }
            }
        }
    """)
    expect(run(CFABRIC, "--library=cfbox", "-H", header, "--gir", gir,
               "-shared", "-o", library, source, cwd=directory))
    vapi = (directory / "cfbox.vapi").read_text()
    assert "class ValueBox<T>" in vapi
    assert "class TextBox : CfBox.ValueBox<string>" in vapi
    assert "class ForwardBox<U> : CfBox.ValueBox<U>" in vapi
    assert "introspectable=\"0\"" in gir.read_text()
    gir_compiler = shutil.which("g-ir-compiler")
    if gir_compiler:
        expect(run(gir_compiler, gir, "-o", directory / "CfBox-1.0.typelib"))
    bridge = fixture(directory, "consumer.c", """
        #include "cfbox.h"
        #include <string.h>

        static int copies, releases;

        static gpointer copy_value(gpointer value) {
            copies++;
            return g_strdup(value);
        }

        static void release_value(gpointer value) {
            releases++;
            g_free(value);
        }

        int main(void) {
            char *text = g_strdup("initial");
            CfBoxValueBox *box = cf_box_value_box_new(G_TYPE_STRING, copy_value, release_value, text);
            g_free(text);
            if (copies != 1 || releases || G_TYPE_FROM_INSTANCE(box) != cf_box_value_box_get_type()) return 1;
            GType item_type = G_TYPE_INVALID;
            g_object_get(box, "t-type", &item_type, NULL);
            if (item_type != G_TYPE_STRING) return 4;
            char *saved = cf_box_value_box_read(box);
            cf_box_value_box_write(box, "replacement");
            if (copies != 3 || releases != 1 || strcmp(saved, "initial")) return 2;
            g_free(saved);
            g_object_unref(box);
            if (releases != 2) return 3;
            box = g_object_new(cf_box_value_box_get_type(), "t-type", G_TYPE_STRING,
                               "t-dup-func", copy_value, "t-destroy-func", release_value, NULL);
            cf_box_value_box_write(box, "native");
            g_object_unref(box);
            if (copies != 4 || releases != 3) return 5;
            CfBoxTextBox *derived = cf_box_text_box_new("inherited");
            if (!g_type_is_a(G_TYPE_FROM_INSTANCE(derived), cf_box_value_box_get_type())) return 6;
            saved = cf_box_value_box_read((CfBoxValueBox *)derived);
            g_object_unref(derived);
            int ok = !strcmp(saved, "inherited");
            g_free(saved);
            if (!ok) return 7;
            CfBoxNumberBox *number = cf_box_number_box_new(0);
            gpointer result = cf_box_value_box_transform((CfBoxValueBox *)number, GINT_TO_POINTER(-43));
            int direct = cf_box_number_box_transform(number, -43);
            g_object_unref(number);
            return GPOINTER_TO_INT(result) == -42 && direct == -42 ? 0 : 8;
        }
    """)
    executable = directory / "consumer"
    rpath = f"-Wl,-rpath,{directory}"
    flags = shlex.split(run(pkg_config, "--cflags", "--libs", "gobject-2.0").stdout)
    expect(run("cc", "-o", executable, bridge, library, rpath, *flags))
    expect(run(executable))
    client = fixture(directory, "consumer.vala", """
        class TrackedItem : Object {
            public static bool destroyed;
            ~TrackedItem () { destroyed = true; }
        }
        CfBox.ValueBox<TrackedItem> make () {
            var item = new TrackedItem ();
            return new CfBox.ForwardBox<TrackedItem> (item);
        }
        void main () {
            var text = new CfBox.ValueBox<string> ("hello");
            assert (text.read () == "hello");
            var derived = new CfBox.TextBox ("inherited");
            assert (derived.read () == "inherited");
            CfBox.ValueBox<string> text_base = derived;
            assert (text_base.transform ("one") == "one!" && derived.transform ("two") == "two!");
            var number = new CfBox.NumberBox (0);
            CfBox.ValueBox<int> number_base = number;
            assert (number_base.transform (-43) == -42 && number.transform (41) == 42);
            {
                var box = make ();
                assert (box.get_type ().is_a (text.get_type ()));
                assert (box.read () != null && !TrackedItem.destroyed);
            }
            assert (TrackedItem.destroyed);
        }
    """)
    expect(run(CFABRIC, "--pkg", "gobject-2.0", "--vapidir", directory, "--pkg", "cfbox",
               "-o", executable, client, library, rpath))
    expect(run(executable))
    valac = shutil.which("valac")
    if valac:
        expect(run(valac, "--vapidir", directory, "--pkg", "cfbox", "-o", executable,
                   "-X", f"-I{directory}", "-X", library, "-X", rpath, client, cwd=directory))
        expect(run(executable))
        reference = directory / "reference"
        reference.mkdir()
        expect(run(valac, "-C", "--basedir", directory, "-d", reference, "--library=cfbox",
                   "-H", reference / "cfbox.h", "--vapi", reference / "cfbox.vapi", source, cwd=reference))
        native = reference / library.name
        shared = ("-dynamiclib",) if sys.platform == "darwin" else ("-shared", "-fPIC")
        expect(run("cc", *shared, "-o", native, reference / "box.c", *flags))
        expect(run(CFABRIC, "--pkg", "gobject-2.0", "--vapidir", reference, "--pkg", "cfbox",
                   "-o", executable, client, native, f"-Wl,-rpath,{reference}"))
        expect(run(executable))


def test_public_api(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not hosted or not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    directory = directory / "public-api"
    directory.mkdir()
    library = directory / ("libdemo.dylib" if sys.platform == "darwin" else "libdemo.so")
    header = directory / "demo.h"
    vapi = directory / "demo.vapi"
    gir = directory / "Demo-1.0.gir"
    source = fixture(directory, "meter.vala", """
        namespace Demo {
            public class Meter : GLib.Object {
                public int value { get; set; }
                public int reading () { return value; }
            }
            private int scale (int n) { return 2 * n; }
        }
    """)
    helper = fixture(directory, "demo.vala", """
        namespace Demo {
            public enum Level { BASE = 20, NEXT, [CCode (cname = "DEMO_FINAL_LEVEL")] FINAL = 42 }
            [Flags] public enum Option { LEFT, RIGHT }
            [CCode (quark_function = "demo_custom_service_error")]
            public errordomain ServiceError { FAILED = 42, BUSY }
            public int answer (int n, out int doubled) { doubled = scale (n); return 42; }
            public Level select_level (Option choices, Level previous) {
                return choices == (Option.LEFT | Option.RIGHT) && previous == Level.NEXT ?
                       Level.FINAL : Level.BASE;
            }
            public string message () { return "hello"; }
            public void fail () throws ServiceError.FAILED {
                throw new ServiceError.FAILED ("failed");
            }
        }
    """)
    expect(run(CFABRIC, "--library=demo", "-H", header, "--gir", gir,
               "-shared", "-o", library, source, helper, cwd=directory))
    for metadata in (header, vapi, gir):
        assert "demo_scale" not in metadata.read_text()
    assert 'name="value"' in gir.read_text()
    assert '<bitfield name="Option"' in gir.read_text()
    assert 'c:identifier="DEMO_LEVEL_NEXT" value="21"' in gir.read_text()
    assert 'glib:error-domain="demo-service-error-quark"' in gir.read_text()
    assert "throws Demo.ServiceError" in vapi.read_text()
    gir_compiler = shutil.which("g-ir-compiler")
    if gir_compiler:
        expect(run(gir_compiler, gir, "-o", directory / "Demo-1.0.typelib"))
    rpath = f"-Wl,-rpath,{directory}"
    executable = directory / "consumer"
    bridge = fixture(directory, "consumer.c", """
        #include "demo.h"
        #include <string.h>

        int main(void) {
            DemoMeter *meter = demo_meter_new();
            if (!meter || !G_TYPE_CHECK_INSTANCE_TYPE(meter, demo_meter_get_type())) return 1;
            demo_meter_set_value(meter, 20);
            int measured = demo_meter_reading(meter);
            g_object_unref(meter);
            int doubled;
            char *message = demo_message();
            GError *error = NULL;
            demo_fail(&error);
            int valid = demo_answer(21, &doubled) == 42 && strcmp(message, "hello") == 0 &&
                        demo_select_level(DEMO_OPTION_LEFT | DEMO_OPTION_RIGHT, DEMO_LEVEL_NEXT) == DEMO_FINAL_LEVEL &&
                        G_TYPE_IS_ENUM(demo_level_get_type()) && G_TYPE_IS_FLAGS(demo_option_get_type()) &&
                        G_TYPE_IS_ENUM(demo_service_error_get_type()) &&
                        demo_service_error_quark() == demo_custom_service_error() &&
                        g_error_matches(error, DEMO_SERVICE_ERROR, DEMO_SERVICE_ERROR_FAILED);
            g_clear_error(&error);
            g_free(message);
            return valid && measured == 20 ? doubled : 2;
        }
    """)
    flags = shlex.split(run(pkg_config, "--cflags", "--libs", "gobject-2.0").stdout)
    expect(run("cc", "-o", executable, bridge, library, rpath, *flags))
    expect(run(executable), code=42)
    client = fixture(directory, "consumer.vala", """
        int main () {
            int doubled;
            int answer = Demo.answer (21, out doubled);
            var meter = new Demo.Meter ();
            meter.set_value (20);
            Demo.Level level = Demo.select_level (Demo.Option.LEFT | Demo.Option.RIGHT, Demo.Level.NEXT);
            try { Demo.fail (); return 2; }
            catch (Demo.ServiceError.FAILED error) {
                if (error.message != "failed") return 3;
            } catch (Demo.ServiceError error) { return 4; }
            return answer == 42 && meter.reading () == 20 && Demo.message () == "hello" &&
                   level == Demo.Level.FINAL && typeof (Demo.Level).name () == "DemoLevel" ? doubled : 1;
        }
    """)
    expect(run(CFABRIC, "--vapidir", directory, "--pkg", "demo", "-o", executable,
               client, library, rpath))
    expect(run(executable), code=42)
    valac = shutil.which("valac")
    if valac:
        expect(run(valac, "--vapidir", directory, "--pkg", "demo", "-o", executable,
                   "-X", f"-I{directory}", "-X", library, "-X", rpath, client, cwd=directory))
        expect(run(executable), code=42)


def test_exported_delegates(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not hosted or not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    directory = directory / "exported-delegates"
    directory.mkdir()
    examples = ROOT / "examples"
    source = examples / "vala/exported_delegates.vala"
    vala_client = examples / "vala/exported_delegates_client.vala"
    c_client = examples / "c/vala/exported_delegates_client.c"
    library = directory / ("libdelegate-demo.dylib" if sys.platform == "darwin" else "libdelegate-demo.so")
    gir = directory / "DelegateDemo-1.0.gir"
    output = "exported delegates: 42\n"
    expect(run(CFABRIC, "--library=delegate-demo", "-H", "delegate_demo.h", "--gir", gir,
               "-shared", "-o", library, source, cwd=directory))

    compiler = shutil.which("g-ir-compiler")
    if compiler:
        expect(run(compiler, gir, "-o", directory / "DelegateDemo-1.0.typelib"))
    metadata = gir.read_text()
    assert 'closure="1" scope="notified" destroy="2"' in metadata
    borrowed = metadata.split('c:identifier="delegate_demo_view_saved"', 1)[1].split("</function>", 1)[0]
    assert 'closure="1" scope="call"' in borrowed
    assert 'name="result_target" transfer-ownership="none" direction="out" optional="1"' in borrowed
    borrowed_refs = metadata.split('c:identifier="delegate_demo_borrow_saved"', 1)[1].split("</function>", 1)[0]
    assert 'direction="out" nullable="1" optional="1" closure="1" scope="call"' in borrowed_refs
    assert 'direction="inout" nullable="1" closure="3" scope="call"' in borrowed_refs
    owned_ref = metadata.split('c:identifier="delegate_demo_replace"', 1)[1].split("</function>", 1)[0]
    assert 'direction="inout" nullable="1" closure="1" scope="notified" destroy="2"' in owned_ref

    flags = shlex.split(run(pkg_config, "--cflags", "--libs", "gobject-2.0").stdout)
    rpath = f"-Wl,-rpath,{directory}"
    executable = directory / "c_client"
    expect(run("cc", "-I", directory, "-o", executable, c_client, library, rpath, *flags))
    expect(run(executable), output)
    executable = directory / "cfabric_client"
    expect(run(CFABRIC, "--vapidir", directory, "--pkg", "delegate-demo", "-o", executable,
               vala_client, library, rpath))
    expect(run(executable), output)

    valac = shutil.which("valac")
    if valac:
        executable = directory / "valac_client"
        expect(run(valac, "--disable-warnings", "-X", "-w", "--vapidir", directory, "--pkg", "delegate-demo",
                   "-o", executable, "-X", f"-I{directory}", "-X", library, "-X", rpath, vala_client, cwd=directory))
        expect(run(executable), output)
        reference = directory / "reference"
        reference.mkdir()
        expect(run(valac, "-C", "--basedir", source.parent, "-d", reference, "--library=delegate-demo",
                   "-H", reference / "delegate_demo.h", "--vapi", reference / "delegate-demo.vapi",
                   source, cwd=reference))
        reference_library = reference / library.name
        shared = ("-dynamiclib",) if sys.platform == "darwin" else ("-shared", "-fPIC")
        expect(run("cc", *shared, "-o", reference_library, reference / "exported_delegates.c", *flags))
        reference_c_client = reference / "c_client"
        expect(run("cc", "-DVALAC_WORKAROUND", "-I", reference, "-o", reference_c_client, c_client, reference_library,
                   f"-Wl,-rpath,{reference}", *flags))
        expect(run(reference_c_client), output)
        expect(run(CFABRIC, "--vapidir", reference, "--pkg", "delegate-demo", "-o", executable,
                   vala_client, reference_library, f"-Wl,-rpath,{reference}"))
        expect(run(executable), output)


def test_exported_variadic(directory):
    if sys.platform not in ("darwin", "linux") or platform.machine().lower() not in (
            "arm64", "aarch64", "x86_64", "amd64"):
        return
    directory = directory / "exported-variadic"
    directory.mkdir()
    examples = ROOT / "examples"
    source = examples / "vala/exported_variadic.vala"
    vala_client = examples / "vala/exported_variadic_client.vala"
    c_client = examples / "c/vala/exported_variadic_client.c"
    library = directory / ("libvariadic-demo.dylib" if sys.platform == "darwin" else "libvariadic-demo.so")
    gir = directory / "VariadicDemo-1.0.gir"
    output = "exported variadic: 42\n"
    expect(run(CFABRIC, "--profile=posix", "--library=variadic-demo", "-H", "variadic_demo.h", "--gir", gir,
               "-shared", "-o", library, source, cwd=directory))

    metadata = gir.read_text()
    assert metadata.count("<varargs/>") == 3
    assert metadata.count('introspectable="0"') == 4
    assert '<type name="va_list" c:type="va_list"/>' in metadata
    compiler = shutil.which("g-ir-compiler")
    if compiler:
        expect(run(compiler, gir, "-o", directory / "VariadicDemo-1.0.typelib"))

    rpath = f"-Wl,-rpath,{directory}"
    executable = directory / "c_client"
    expect(run("cc", "-I", directory, "-o", executable, c_client, library, rpath))
    expect(run(executable), output)
    executable = directory / "cfabric_client"
    expect(run(CFABRIC, "--profile=posix", "--vapidir", directory, "--pkg", "variadic-demo",
               "-o", executable, vala_client, library, rpath))
    expect(run(executable), output)

    valac = shutil.which("valac")
    if valac:
        executable = directory / "valac_client"
        expect(run(valac, "--profile=posix", "--vapidir", directory, "--pkg", "variadic-demo",
                   "-o", executable, "-X", f"-I{directory}", "-X", library, "-X", rpath, vala_client, cwd=directory))
        expect(run(executable), output)


def test_public_array_returns(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not hosted or not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    directory = directory / "public-arrays"
    directory.mkdir()
    library = directory / ("libnumbers.dylib" if sys.platform == "darwin" else "libnumbers.so")
    header = directory / "numbers.h"
    gir = directory / "Numbers-1.0.gir"
    source = fixture(directory, "numbers.vala", """
        namespace Numbers {
            public errordomain Error { EMPTY }
            public int[] bounds (int[] values) throws Error {
                if (values.length == 0) throw new Error.EMPTY ("empty");
                return {values[0], values[values.length - 1]};
            }
            public unowned int[] view (unowned int[] values) { return values; }
            public Sequence[] sequences () { return {new Sequence (), new Sequence ()}; }
            public bool?[] flags () { return {false, null, true}; }
            public void resize (ref int[] values, out string[] words) {
                values = {values[0], 22};
                words = {"first", "last"};
            }
            public void words (out string[] result) { result = {"first", "last"}; }
            public class Sequence : GLib.Object {
                public int[] first () { return {20, 22}; }
                public string[] labels () { return {"first", "last"}; }
                public string[] titles { get; owned set; }
            }
        }
    """)
    expect(run(CFABRIC, "--library=numbers", "-H", header, "--gir", gir,
               "-shared", "-o", library, source, cwd=directory))
    metadata = gir.read_text()
    assert '<return-value transfer-ownership="full"><array length="2" zero-terminated="0" c:type="int32_t*">' in metadata
    assert '<return-value transfer-ownership="none"><array length="2" zero-terminated="0" c:type="int32_t*">' in metadata
    assert 'name="result_length" direction="out"' in metadata
    assert 'name="length0" transfer-ownership="none" direction="inout"' in metadata
    assert '<property name="titles" readable="1" writable="1"><array zero-terminated="1" c:type="char**">' in metadata
    gir_compiler = shutil.which("g-ir-compiler")
    if gir_compiler:
        expect(run(gir_compiler, gir, "-o", directory / "Numbers-1.0.typelib"))
    rpath = f"-Wl,-rpath,{directory}"
    executable = directory / "consumer"
    bridge = fixture(directory, "consumer.c", """
        #include "numbers.h"

        int main(void) {
            int32_t values[] = {20, 99, 22};
            int32_t size = -1;
            GError *error = NULL;
            int32_t *array = numbers_bounds(values, 3, &size, &error);
            if (!array || size != 2 || error || array[0] != 20 || array[1] != 22) return 1;
            g_free(array);
            if (numbers_view(values, 3, &size) != values || size != 3) return 6;
            array = numbers_bounds(values, 3, NULL, NULL);
            if (!array || array[0] != 20) return 2;
            g_free(array);
            array = numbers_bounds(NULL, 0, &size, &error);
            if (array || size != 0 || !g_error_matches(error, numbers_error_quark(), NUMBERS_ERROR_EMPTY)) return 3;
            g_clear_error(&error);
            if (numbers_bounds(NULL, 0, NULL, &error) || !error) return 4;
            g_clear_error(&error);
            NumbersSequence *sequence = numbers_sequence_new();
            char **titles = g_new0(char *, 3);
            titles[0] = g_strdup("prefix");
            titles[1] = g_strdup("suffix");
            numbers_sequence_set_titles(sequence, titles, 2);
            if (numbers_sequence_get_titles(sequence, &size) != titles || size != 2) return 10;
            char **labels = numbers_sequence_labels(sequence, &size);
            if (!labels || size != 2 || labels[2] ||
                g_strcmp0(labels[0], "first") || g_strcmp0(labels[1], "last")) return 7;
            g_strfreev(labels);
            NumbersSequence **sequences = numbers_sequences(&size);
            if (!sequences || size != 2 || sequences[2] ||
                !G_TYPE_CHECK_INSTANCE_TYPE(sequences[0], numbers_sequence_get_type()) ||
                !G_TYPE_CHECK_INSTANCE_TYPE(sequences[1], numbers_sequence_get_type())) return 8;
            g_object_unref(sequences[0]);
            g_object_unref(sequences[1]);
            g_free(sequences);
            gboolean **boxes = numbers_flags(&size);
            if (!boxes || size != 3 || !boxes[0] || *boxes[0] || boxes[1] ||
                !boxes[2] || !*boxes[2] || boxes[3]) return 9;
            g_free(boxes[0]);
            g_free(boxes[2]);
            g_free(boxes);
            array = g_new(int32_t, 1);
            array[0] = 20;
            size = 1;
            char **words = NULL;
            int32_t word_count = -1;
            numbers_resize(&array, &size, &words, &word_count);
            if (size != 2 || array[0] != 20 || array[1] != 22 || word_count != 2 ||
                !words || g_strcmp0(words[1], "last")) return 11;
            g_free(array);
            g_strfreev(words);
            word_count = -1;
            numbers_words(NULL, &word_count);
            if (word_count != 2) return 12;
            numbers_words(&words, NULL);
            if (!words || g_strcmp0(words[0], "first")) return 13;
            g_strfreev(words);
            array = numbers_sequence_first(sequence, &size);
            int result = array && size == 2 ? array[0] + array[1] : 5;
            g_free(array);
            g_object_unref(sequence);
            return result;
        }
    """)
    flags = shlex.split(run(pkg_config, "--cflags", "--libs", "gobject-2.0").stdout)
    expect(run("cc", "-o", executable, bridge, library, rpath, *flags))
    expect(run(executable), code=42)
    client = fixture(directory, "consumer.vala", """
        int main () {
            var sequence = new Numbers.Sequence ();
            string[] titles = {"prefix", "suffix"};
            sequence.set_titles ((owned)titles);
            if (titles != null || sequence.get_titles ()[1] != "suffix") return 7;
            Numbers.Sequence[] sequences = Numbers.sequences ();
            if (sequences.length != 2 || sequences[1].first ().length != 2) return 5;
            bool?[] flags = Numbers.flags ();
            if (flags.length != 3 || flags[0] != false || flags[1] != null || flags[2] != true) return 6;
            int[] resized = {20};
            string[] words;
            Numbers.resize (ref resized, out words);
            if (resized.length != 2 || resized[1] != 22 || words.length != 2 || words[1] != "last") return 8;
            string[] labels = sequence.labels ();
            if (labels.length != 2 || labels[0] != "first" || labels[1] != "last") return 4;
            try {
                int[] first = sequence.first ();
                int[] inputs = {first[0], 99, first[1]};
                int[] values = Numbers.bounds (inputs);
                unowned int[] view = Numbers.view (values);
                if (values.length != 2 || view.length != 2) return 1;
                try { Numbers.bounds (new int[0]); return 3; }
                catch (Numbers.Error.EMPTY error) { }
                return view[0] + view[1];
            } catch (Numbers.Error error) { return 2; }
        }
    """)
    expect(run(CFABRIC, "--vapidir", directory, "--pkg", "numbers", "-o", executable,
               client, library, rpath))
    expect(run(executable), code=42)
    valac = shutil.which("valac")
    if valac:
        expect(run(valac, "--disable-warnings", "--vapidir", directory, "--pkg", "numbers", "-o", executable,
                   "-X", f"-I{directory}", "-X", library, "-X", rpath, client, cwd=directory))
        expect(run(executable), code=42)


def test_native_array_lengths(directory, hosted):
    if not hosted:
        return
    bridge = fixture(directory, "array_lengths.c", """
        #include <stdint.h>
        #include <stdlib.h>

        int32_t *array_with_length_first(size_t *length, int32_t first, const int32_t *more, int32_t count) {
            if (count != 1) abort();
            int32_t *values = malloc(2 * sizeof(*values));
            if (!values) abort();
            values[0] = first;
            values[1] = more[0];
            *length = 2;
            return values;
        }

        const uint8_t *array_with_uint_length(int32_t input, uint32_t *length) {
            static const uint8_t values[] = {42};
            *length = input > 0;
            return input > 0 ? values : NULL;
        }

        const uint8_t *bad_array_length(size_t *length) {
            static const uint8_t value = 0;
            *length = (size_t)INT32_MAX + 1;
            return &value;
        }

        int array_length_after_int(const int32_t *values, int extra, size_t count) {
            if (count != 2) abort();
            return values[0] + values[1] + extra;
        }

        void array_length_before_ref(int32_t *length, int16_t **values,
                                     int16_t **copy, int32_t *copy_length) {
            if (*length != 2 || (*values)[0] != 20 || (*values)[1] != 22) abort();
            *copy = *values;
            *copy_length = *length;
            *values = malloc(sizeof(**values));
            if (!*values) abort();
            (*values)[0] = 42;
            *length = 1;
        }
    """)
    source = fixture(directory, "array_lengths.vala", """
        [CCode (array_length_pos = 0.5, array_length_type = "size_t")]
        extern int[] array_with_length_first (int first, int[] more);
        [CCode (array_length_type = "uint32_t")]
        extern unowned uint8[] array_with_uint_length (int input);
        [CCode (array_length_type = "size_t")]
        extern unowned uint8[] bad_array_length ();
        extern void array_length_before_ref ([CCode (array_length_pos = 0.5)] ref int16[] values, out int16[] copy);
        extern int array_length_after_int ([CCode (array_length_type = "size_t", array_length_pos = 2.1)] int[] values, int n);
        int main (string[] args) {
            if (array_length_after_int ({10, 20}, 12) != 42) return 1;
            if (args.length > 1) return bad_array_length ().length;
            int[] more = {22};
            int[] values = array_with_length_first (20, more);
            unowned uint8[] bytes = array_with_uint_length (1);
            if (values.length != 2 || bytes.length != 1 || bytes[0] != 42 ||
                array_with_uint_length (0).length != 0) return 1;
            int16[] original = {20, 22};
            int16[] copied;
            array_length_before_ref (ref original, out copied);
            return original.length == 1 && original[0] == 42 && copied.length == 2 &&
                   copied[0] == values[0] && copied[1] == values[1] ? 42 : 2;
        }
    """)
    object_file = directory / "array_lengths.o"
    expect(run("cc", "-c", "-o", object_file, bridge))
    for profile in ("gobject", "posix"):
        executable = directory / f"array_lengths_{profile}"
        expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source, object_file))
        expect(run(executable), code=42)
        assert run(executable, "bad-length").returncode < 0


def test_inet_address_bytes(directory, hosted):
    source = fixture(directory, "inet_address_bytes.vala", """
        class CustomAddress : InetAddress {
            private uint8[] custom_bytes = {192, 0, 2, 42};

            public CustomAddress () {
                uint8[] original = {127, 0, 0, 1};
                Object (family: SocketFamily.IPV4, bytes: (void*) original);
            }
            public override unowned uint8[] to_bytes () { return custom_bytes; }
        }

        #if NATIVE_SLOT
        extern int slot_last_byte (InetAddress address);
        #endif

        int main () {
            var ipv4 = new InetAddress.from_string ("192.0.2.1");
            var ipv6 = new InetAddress.from_string ("2001:db8::1");
            unowned uint8[] address = ipv4.to_bytes ();
            if (address.length != 4 || address[0] != 192 || address[3] != 1) return 1;
            address = ipv6.to_bytes ();
            if (address.length != 16 || address[0] != 0x20 || address[15] != 1) return 2;
            var custom = new CustomAddress ();
            address = custom.to_bytes ();
            if (address.length != 4) return 3;
            #if NATIVE_SLOT
            return slot_last_byte (custom);
            #else
            return 42;
            #endif
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        bridge = fixture(directory, "inet_address_slot.c", """
            #include <gio/gio.h>

            int slot_last_byte(GInetAddress *address) {
                GInetAddressClass *klass = G_INET_ADDRESS_GET_CLASS(address);
                const guint8 *bytes = klass->to_bytes(address);
                return bytes && g_inet_address_get_native_size(address) == 4 && bytes[0] == 192 ? bytes[3] : -1;
            }
        """)
        object_file = directory / "inet_address_slot.o"
        flags = shlex.split(run("pkg-config", "--cflags", "gio-2.0").stdout)
        expect(run("cc", "-c", "-o", object_file, bridge, *flags))
        executable = directory / "inet_address_bytes"
        expect(run(*args, "-D", "NATIVE_SLOT", "-o", executable, source, object_file))
        expect(run(executable), code=42)


def test_native_terminated_arrays(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    valac = shutil.which("valac")
    if valac and pkg_config and run(pkg_config, "--exists", "glib-2.0").returncode == 0:
        languages = fixture(directory, "imported_languages.vala", """
            int main () {
                unowned string[] languages = GLib.Intl.get_language_names ();
                foreach (unowned string language in languages) {
                    if (language == "C") return 42;
                }
                return 1;
            }
        """)
        env = {**os.environ, "LC_ALL": "C", "LANGUAGE": "C"}
        expect(run(CFABRIC, "--pkg", "glib-2.0", languages, env=env), code=42)
        reference = directory / "reference_imported_languages"
        expect(run(valac, "--directory", directory, "-o", reference, languages, cwd=directory))
        expect(run(reference, env=env), code=42)
        environment = fixture(directory, "owned_environ.vala", """
            int main () {
                string[] before = {"one=1", "two=2"};
                string[] after = Environ.set_variable (before[0:1], "two", "42");
                if (before[1] != "two=2" || Environ.get_variable (after, "one") != "1") return 1;
                string[] reduced = Environ.unset_variable ((owned) after, "one");
                return reduced.length == 1 && Environ.get_variable (reduced, "two") == "42" ? 42 : 2;
            }
        """)
        expect(run(CFABRIC, "--pkg", "glib-2.0", environment), code=42)
        if hosted:
            executable = directory / "owned_environ"
            expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, environment))
            expect(run(executable), code=42)
    if not hosted:
        return
    bridge = fixture(directory, "terminated_arrays.c", """
        #include <stdint.h>
        #include <stdlib.h>

        int16_t *terminated_numbers(const int16_t *input, int32_t count) {
            if (count != 2) abort();
            int16_t *array = calloc(3, sizeof(*array));
            if (!array) abort();
            array[0] = input[0];
            array[1] = input[1];
            return array;
        }

        const char **terminated_words(int32_t present) {
            static const char *words[] = {"first", "last", NULL};
            return present ? words : NULL;
        }

        const double *terminated_floats(void) {
            static const double values[] = {20.0, 22.0, -0.0};
            return values;
        }
    """)
    source = fixture(directory, "terminated_arrays.vala", """
        [CCode (array_length = false, array_null_terminated = true)]
        extern int16[] terminated_numbers (int16[] input);
        [CCode (array_length = false, array_null_terminated = true)]
        extern unowned string[] terminated_words (int present);
        [CCode (array_length = false, array_null_terminated = true)]
        extern unowned double[] terminated_floats ();
        int main () {
            int16[] input = {20, 22};
            int16[] numbers = terminated_numbers (input);
            unowned string[] words = terminated_words (1);
            unowned double[] floats = terminated_floats ();
            if (numbers.length != 2 || words.length != 2 || words[1] != "last" ||
                terminated_words (1).length != 2 ||
                terminated_words (0).length != 0 || floats.length != 2 || floats[0] != 20.0)
                return 1;
            return numbers[0] + numbers[1];
        }
    """)
    object_file = directory / "terminated_arrays.o"
    expect(run("cc", "-c", "-o", object_file, bridge))
    for profile in ("gobject", "posix"):
        executable = directory / f"terminated_arrays_{profile}"
        expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source, object_file))
        expect(run(executable), code=42)


def test_owned_string_arrays(directory, hosted):
    source = fixture(directory, "owned_string_arrays.vala", """
        string[] fresh () {
            string last = "%s".printf ("tail");
            return {"head", last};
        }
        int main (string[] args) {
            if (args.length > 1) args[0] = "changed";
            string[] owners = fresh ();
            string[] copy = owners;
            unowned string[] view = owners;
            view[0] = "%s".printf ("new");
            string[] sliced = owners[0:1];
            owners += copy[1];
            owners[1] = owners[0];
            copy = copy;
            string[] slots = new string[2];
            slots[1] = owners[2];
            string tail = fresh ()[1];
            if ((args.length > 1 && args[0] != "changed") ||
                copy[0] != "head" || owners[0] != "new" || owners[1] != "new" ||
                sliced[0] != "new" || owners.length != 3 || slots[0] != null ||
                slots[1] != "tail" || tail != "tail") return 1;
            return 42;
        }
    """)
    env = {**os.environ, "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, "probe", env=env), code=42)
        if hosted:
            executable = directory / f"owned_strings_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, "probe", env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_owned_strings"
        expect(run(valac, "--disable-warnings", "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)
    pkg_config = shutil.which("pkg-config")
    if pkg_config and run(pkg_config, "--exists", "glib-2.0").returncode == 0:
        split = fixture(directory, "owned_native_strings.vala", """
            [CCode (cname = "g_strsplit", array_length = false, array_null_terminated = true)]
            extern string[] split (string input, string delimiter, int maximum);
            int main () {
                string[] words = split ("first,last", ",", 0);
                string[] copy = words;
                words[1] = "changed";
                return words.length == 2 && words[1] == "changed" &&
                       copy[0] == "first" && copy[1] == "last" ? 42 : 1;
            }
        """)
        expect(run(CFABRIC, "--pkg", "glib-2.0", split, env=env), code=42)


def test_owned_object_arrays(directory, hosted):
    source = fixture(directory, "owned_object_arrays.vala", """
        class TrackNode {
            public static int destroyed;
            public int value;
            public TrackNode (int value) { this.value = value; }
            ~TrackNode () { destroyed++; }
        }
        class DerivedNode : TrackNode {
            public DerivedNode (int value) { base (value); }
        }
        TrackNode[] fresh () {
            return {new TrackNode (20), new TrackNode (22)};
        }
        int main () {
            {
                TrackNode[] owners = fresh ();
                TrackNode[] copy = owners;
                unowned TrackNode[] view = owners;
                view[0] = new TrackNode (11);
                TrackNode[] slice = owners[0:1];
                owners[0] = owners[1];
                owners += copy[0];
                TrackNode?[] slots = new TrackNode?[2];
                slots[1] = owners[0];
                if (slots[0] != null || slots[1].value != 22 || slice[0].value != 11 ||
                    TrackNode.destroyed != 0 || owners.length != 3 || copy[0].value != 20) return 1;
            }
            if (TrackNode.destroyed != 3) return 2;
            {
                var retained = fresh ()[1];
                if (TrackNode.destroyed != 4 || retained.value != 22) return 3;
            }
            if (TrackNode.destroyed != 5) return 4;
            DerivedNode[] children = {new DerivedNode (42)};
            TrackNode[] upcast = children;
            TrackNode[]? missing = null;
            return missing == null ? upcast[0].value : 5;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, env=env), code=42)
        if hosted:
            executable = directory / f"owned_objects_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_owned_objects"
        expect(run(valac, "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_owned_record_arrays(directory, hosted):
    source = fixture(directory, "owned_record_arrays.vala", """
        class TrackOwner {
            public static int destroyed;
            public int value;
            public TrackOwner (int value) { this.value = value; }
            ~TrackOwner () { destroyed++; }
        }
        struct Entry {
            public TrackOwner owner;
            public string label;
            public Entry (TrackOwner owner, string label) { this.owner = owner; this.label = label; }
        }
        struct PlainPair {
            public int first;
            public int last;
            public PlainPair (int first, int last) { this.first = first; this.last = last; }
        }
        Entry[] entries () {
            return {Entry (new TrackOwner (20), "first"), Entry (new TrackOwner (22), "last")};
        }
        PlainPair[] pairs () { return {PlainPair (20, 22)}; }
        #if GOBJECT && !REFERENCE_COMPILER
        errordomain ArrayError { FAILED }
        Entry fail_entry () throws ArrayError { throw new ArrayError.FAILED ("failed"); }
        #endif
        int main () {
            {
                Entry[] rows = entries ();
                Entry[] copy = rows;
                rows += rows[0];
                rows[0].label = "other";
                rows[1] = copy[0];
                Entry[] tail = rows[1:];
                if (tail.length != 2 || tail[1].owner.value != 20 || TrackOwner.destroyed != 0 ||
                    copy[0].label != "first" || tail[0].label != "first") return 1;
            }
            if (TrackOwner.destroyed != 2) return 2;
            {
                Entry retained = entries ()[1];
                if (retained.owner.value != 22 || retained.label != "last" ||
                    TrackOwner.destroyed != 3) return 3;
            }
            if (TrackOwner.destroyed != 4) return 4;
            #if GOBJECT && !REFERENCE_COMPILER
            try {
                Entry[] partial = {Entry (new TrackOwner (1), "partial"), fail_entry ()};
                return partial.length + 5;
            } catch (ArrayError error) {
                if (TrackOwner.destroyed != 5) return 5;
            }
            #endif
            PlainPair pair = pairs ()[0];
            return pair.first + pair.last;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, env=env), code=42)
        if hosted:
            executable = directory / f"owned_records_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_owned_records"
        expect(run(valac, "-D", "REFERENCE_COMPILER", "--directory", directory, "-o", executable,
                   source, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_boxed_value_arrays(directory, hosted):
    source = fixture(directory, "boxed_value_arrays.vala", """
        class TrackBox {
            public static int destroyed;
            public int value;
            public TrackBox (int value) { this.value = value; }
            ~TrackBox () { destroyed++; }
        }
        struct EntryBox {
            public TrackBox owner;
            public string label;
            public EntryBox (int n) {
                owner = new TrackBox (n);
                label = "slot";
            }
        }
        EntryBox?[] entries () { return {EntryBox (22), null}; }
        int?[] initial () { return {20, null, 22}; }
        int main () {
            int?[] numbers = initial ();
            int?[] copy = numbers;
            numbers[0] = 11;
            numbers += copy[0];
            int?[] tail = numbers[2:];
            bool?[] flags = new bool?[3];
            flags[0] = false;
            flags[2] = true;
            if (numbers[1] != null || copy[0] != 20 || tail.length != 2 || tail[1] != 20 ||
                flags[0] != false || flags[1] != null || flags[2] != true ||
                initial ()[0] != 20) return 1;
            {
                EntryBox?[] owners = entries ();
                EntryBox?[] backup = owners;
                owners[0] = EntryBox (11);
                if (backup[0] == null || owners[1] != null || TrackBox.destroyed != 0) return 2;
                EntryBox found = (EntryBox)backup[0];
                if (found.label != "slot" || found.owner.value != 22) return 3;
            }
            if (TrackBox.destroyed != 2) return 4;
            return (int)tail[0] + (int)tail[1];
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, env=env), code=42)
        if hosted:
            executable = directory / f"boxed_arrays_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_boxed_arrays"
        expect(run(valac, "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_array_fields(directory, hosted):
    declarations = fixture(directory, "array_field_declarations.vala", """
        namespace SharedFields { public int[] common; }
    """)
    source = fixture(directory, "array_fields.vala", """
        class ItemOwner {
            public static int closed;
            ~ItemOwner () { closed++; }
        }
        class ArrayOwner {
            public static string[] labels = {"outer", "inner"};
            public int[] values = {20, 22};
            public ItemOwner[] items = {new ItemOwner ()};
            #if GOBJECT
            protected class int[] shared = {10, 11};
            public int class_value () { return shared[0]; }
            #endif
        }
        #if GOBJECT
        class DerivedOwner : ArrayOwner {
            class construct { shared[0] = 100; }
        }
        #endif
        struct PacketData {
            public string[] words;
            public PacketData () {
                string[] input = {"first", "second"};
                words = input;
            }
        }
        int main () {
            {
                var owner = new ArrayOwner ();
                SharedFields.common = owner.values;
                owner.values += 3;
                owner.items += new ItemOwner ();
                if (owner.values.length != 3 || owner.items.length != 2 || ArrayOwner.labels[1] != "inner" ||
                    SharedFields.common.length != 2 || ItemOwner.closed != 0) return 1;
                #if GOBJECT
                var derived = new DerivedOwner ();
                if (derived.class_value () != 100) return 2;
                #if !REFERENCE_COMPILER
                if (owner.class_value () != 10) return 2;
                #endif
                #endif
            }
            #if GOBJECT
            if (ItemOwner.closed != 3) return 3;
            #else
            if (ItemOwner.closed != 2) return 3;
            #endif
            var item = PacketData ();
            var copy = item;
            item.words[0] = "changed";
            item.words += "third";
            int[] detached = new ArrayOwner ().values;
            if (copy.words[0] != "first" || item.words.length != 3 || detached[1] != 22) return 4;
            return SharedFields.common[0] + SharedFields.common[1];
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, declarations, env=env), code=42)
        if hosted:
            executable = directory / f"array_fields_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source, declarations))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_array_fields"
        expect(run(valac, "-D", "REFERENCE_COMPILER", "--directory", directory, "-o", executable,
                   source, declarations, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_array_properties(directory, hosted):
    source = fixture(directory, "array_properties.vala", """
        class PropertyOwner {
            public int[] counts { get; set; default = {20, 22}; }
            public string[] names { get; private set; }
            public static int[] shared { get; set; default = {40, 2}; }
            private int[] backing = {19, 22};
            public int[] borrowed {
                get { return backing; }
                set { backing = value; }
            }
            public int[] snapshot { owned get { return backing; } }
            public virtual int[] reads { owned get { return {20, 22}; } }
            public PropertyOwner () {
                string[] labels = {"one", "two"};
                names = labels;
            }
        }
        class DerivedProperty : PropertyOwner {
            public override int[] reads { owned get { return {2, 40}; } }
        }
        int main () {
            PropertyOwner instance = new DerivedProperty ();
            if (instance.counts.length != 2 || instance.counts[0] != 20) return 1;
            int[] vector = {1, 21};
            instance.borrowed = vector;
            int[] snapshot = instance.snapshot;
            unowned int[] borrow = instance.borrowed;
            borrow[0] = 22;
            instance.names[0] = "changed";
            instance.counts = vector;
            instance.counts[0] = 20;
            if (snapshot[0] != 1 || instance.borrowed[0] != 22 || instance.names[0] != "changed" ||
                instance.counts[0] != 20 || PropertyOwner.shared[0] != 40) return 2;
            return instance.reads[0] + instance.reads[1];
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, env=env), code=42)
        if hosted:
            executable = directory / f"array_properties_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_array_properties"
        expect(run(valac, "--disable-warnings", "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)
    invalid = fixture(directory, "array_property_borrowed_local.vala", """
        class PropertyOwner {
            public int[] values {
                get { int[] local = {20, 22}; return local; }
            }
        }
        int main () { return 0; }
    """)
    rejected = run(CFABRIC, invalid)
    assert rejected.returncode and "cannot return an owning array as unowned" in rejected.stderr, rejected.stderr


def test_variadic_strv_property(directory, hosted):
    source = fixture(directory, "variadic_strv_property.vala", """
        class ListObject : Object {
            public string[] names { get; set; }
        }
        int main () {
            ListObject target = new ListObject ();
            string[] names = {"selected", "unused"};
            target.set ("names", names[0:1]);
            return target.names.length == 1 && target.names[0] == "selected" ? 42 : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "variadic_strv_property"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_strv_properties(directory, hosted):
    pkg_config = shutil.which("pkg-config")
    if not hosted or not pkg_config or run(pkg_config, "--exists", "gobject-2.0").returncode:
        return
    source = fixture(directory, "native_strv_properties.vala", """
        class PropertyOwner : GLib.Object {
            public string?[] names { owned get; set; }
            public string[] seeded { get; construct; }
            public PropertyOwner (string[] names) { Object (seeded: names); }
        }
        extern int probe_strv (PropertyOwner owner);
        int main () {
            string[] input = {"20", "22"};
            var owner = new PropertyOwner (input);
            int changes = 0;
            owner.notify["names"].connect (() => { changes++; });
            string?[] sparse = {"a", null, "tail"};
            owner.names = sparse;
            if (owner.seeded.length != 2 || owner.names.length != 3 ||
                owner.seeded[0] != "20" || changes != 1) return 1;
            int result = probe_strv (owner);
            return changes == 2 ? result : 5;
        }
    """)
    bridge = fixture(directory, "native_strv_properties.c", """
        #include <glib-object.h>

        int probe_strv(GObject *owner) {
            GParamSpec *property = g_object_class_find_property(G_OBJECT_GET_CLASS(owner), "names");
            if (!property || G_PARAM_SPEC_VALUE_TYPE(property) != G_TYPE_STRV) return 2;
            char **out = NULL;
            g_object_get(owner, "names", &out, NULL);
            if (!out || g_strv_length(out) != 1 || g_strcmp0(out[0], "a")) return 3;
            g_strfreev(out);
            char first[] = "20";
            char *items[] = {first, "22", NULL};
            g_object_set(owner, "names", items, NULL);
            first[0] = 'Z';
            g_object_get(owner, "names", &out, NULL);
            if (!out || g_strv_length(out) != 2) return 4;
            int result = (int)(g_ascii_strtoll(out[0], NULL, 10) + g_ascii_strtoll(out[1], NULL, 10));
            g_strfreev(out);
            return result;
        }
    """)
    flags = shlex.split(run(pkg_config, "--cflags", "gobject-2.0").stdout)
    object_file = directory / "native_strv_properties.o"
    expect(run("cc", "-c", "-o", object_file, bridge, *flags))
    executable = directory / "native_strv_properties"
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    expect(run(CFABRIC, "--pkg", "gobject-2.0", "-o", executable, source, object_file))
    expect(run(executable, env=env), code=42)


def test_owned_array_arguments(directory, hosted):
    source = fixture(directory, "owned_array_arguments.vala", """
        class ArrayToken {
            public static int closed;
            public int value;
            public ArrayToken (int n) { value = n; }
            ~ArrayToken () { closed++; }
        }
        class ArraySink {
            public ArrayToken[] tokens { get; owned set; }
        }
        ArrayToken[] take (owned ArrayToken[] input) { return (owned)input; }
        int main () {
            {
                var sink = new ArraySink ();
                ArrayToken[] tokens = {new ArrayToken (20)};
                sink.tokens = (owned)tokens;
                if (tokens != null || tokens.length != 0 || ArrayToken.closed != 0 ||
                    sink.tokens[0].value != 20) return 1;
                ArrayToken[] input = {new ArrayToken (22)};
                sink.tokens = input;
                if (ArrayToken.closed != 1 || input[0].value != 22) return 2;
                var moved = take ((owned)input);
                if (input != null || moved[0].value != 22 || sink.tokens[0].value != 22) return 3;
            }
            return ArrayToken.closed == 2 ? 42 : 4;
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, env=env), code=42)
        if hosted:
            executable = directory / f"owned_array_arguments_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_owned_array_arguments"
        expect(run(valac, "--disable-warnings", "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)


def test_array_references(directory, hosted):
    source = fixture(directory, "array_references.vala", """
        #if GOBJECT && !REFERENCE_COMPILER
        class TrackToken {
            public static int closed;
            ~TrackToken () { closed++; }
        }
        errordomain OutputError { FAILED }
        void fail (out TrackToken[] values) throws OutputError {
            values = {new TrackToken ()};
            throw new OutputError.FAILED ("failed");
        }
        #endif
        void mutate (ref int[] items, out string[] text) {
            items = {items[0], 22};
            text = {"twenty", "two"};
        }
        void forward (ref int[] items, out string[] text) {
            mutate (ref items, out text);
        }
        struct RecordData {
            public int[] values;
            public string[] names;
        }
        int main () {
            int[] numbers = {20};
            string[] text;
            forward (ref numbers, out text);
            if (numbers.length != 2 || text.length != 2 || text[1] != "two") return 1;
            var fields = RecordData ();
            fields.values = {20};
            mutate (ref fields.values, out fields.names);
            if (fields.values.length != 2 || fields.names[0] != "twenty") return 2;
            int[] moved = (owned)fields.values;
            if (fields.values != null || fields.values.length != 0) return 3;
            #if GOBJECT && !REFERENCE_COMPILER
            {
                TrackToken[] original = {new TrackToken (), new TrackToken ()};
                try { fail (out original); return 4; }
                catch (OutputError error) { if (original.length != 2 || TrackToken.closed != 1) return 5; }
            }
            if (TrackToken.closed != 3) return 6;
            #endif
            return moved[0] + moved[1];
        }
    """)
    env = {**os.environ, "G_DEBUG": "fatal-warnings", "MallocScribble": "1", "MALLOC_PERTURB_": "173"}
    for profile in ("gobject", "posix"):
        expect(run(CFABRIC, f"--profile={profile}", source, env=env), code=42)
        if hosted:
            executable = directory / f"array_references_{profile}"
            expect(run(CFABRIC, f"--profile={profile}", "-o", executable, source))
            expect(run(executable, env=env), code=42)
    valac = shutil.which("valac")
    if valac:
        executable = directory / "reference_array_references"
        expect(run(valac, "--disable-warnings", "-D", "REFERENCE_COMPILER", "--directory", directory,
                   "-o", executable, source, cwd=directory))
        expect(run(executable, env=env), code=42)
    invalid = fixture(directory, "array_reference_mismatch.vala", """
        void replace (ref int[] values) { values = {42}; }
        void call (int[] borrowed) { replace (ref borrowed); }
        int main () { return 0; }
    """)
    rejected = run(CFABRIC, invalid)
    assert rejected.returncode and "ref/out argument does not match" in rejected.stderr, rejected.stderr


def test_numeric_ordering(directory, hosted):
    source = fixture(directory, "numeric_ordering.vala", """
        int main () {
            if (int.min (42, -17) != -17 || int64.max (int64.MIN, -4200000000L) != -4200000000L)
                return 1;
            if (uint64.max (uint64.MAX, 42) != uint64.MAX || uint.min (uint.MAX, 1U) != 1U)
                return 2;
            if (double.max (-1.25, 0.0) != 0.0 || double.min (1.25, -2.0) != -2.0)
                return 3;
            int value = 99;
            if (value.clamp (-5, 42) != 42 || (-99).clamp (-5, 42) != -5 ||
                (4).clamp (-5, 42) != 4) return 4;
            return 42;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "numeric_ordering"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_scalar_strings(directory, hosted):
    source = fixture(directory, "scalar_strings.vala", """
        int main () {
            bool yes = true, no = false;
            if (yes.to_string () != "true" || no.to_string () != "false")
                return 1;
            int value = -42;
            uint64 limit = uint64.MAX;
            if (value.to_string () != "-42" || limit.to_string () != "18446744073709551615")
                return 2;
            if (value.to_string ("%+05d") != "-0042" || 1.25.to_string () != "1.25")
                return 3;
            var ascii = 'A';
            unichar lambda = 955;
            const string SIGNED_FORMAT = "%" + int64.FORMAT;
            const string UNSIGNED_FORMAT = "%" + uint64.FORMAT_MODIFIER + "u";
            if (SIGNED_FORMAT.printf (-4200000000L) != "-4200000000" ||
                UNSIGNED_FORMAT.printf (limit) != limit.to_string ()) return 4;
            return ascii.to_string () == "A" && lambda.to_string () == "λ" ? 42 : 5;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "scalar_strings"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_signal_async_continuation(directory, hosted):
    source = fixture(directory, "signal_async_continuation.vala", """
        class Gate : Object {
            public signal void opened ();
            public void schedule () {
                Idle.add (() => {
                    opened ();
                    return Source.REMOVE;
                });
            }
        }
        async int main () {
            var gate = new Gate ();
            ulong handler = gate.opened.connect (() => { main.callback (); });
            gate.schedule ();
            yield;
            gate.disconnect (handler);
            return 42;
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "signal_async_continuation"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_nested_signal_capture(directory, hosted):
    source = fixture(directory, "nested_signal_capture.vala", """
        delegate int Saved ();
        class Channel : Object {
            public signal void report (int amount, string text);
        }
        int main () {
            var channel = new Channel ();
            Saved result = () => 0;
            channel.report.connect ((amount, text) => {
                result = () => amount + text.length;
                amount++;
            });
            channel.report (38, "foo");
            return result ();
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "nested_signal_capture"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_unowned_var_capture(directory, hosted):
    source = fixture(directory, "unowned_var_capture.vala", """
        class Channel : GLib.Object {
            public signal void report ();
            public int number = 42;
        }
        int seen;
        void connect (Channel source) {
            unowned var borrowed = source;
            source.report.connect (() => { seen = borrowed.number; });
        }
        int main () {
            Channel? source = new Channel ();
            GLib.WeakRef weak_source = GLib.WeakRef (source);
            connect (source);
            source.report ();
            source = null;
            return weak_source.get () == null ? seen : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "unowned_var_capture"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_signal_closure_receiver(directory, hosted):
    source = fixture(directory, "signal_closure_receiver.vala", """
        public class Channel : GLib.Object {
            public signal void report (int value);
            private int offset = 2;
            public ulong watch (Channel source) {
                return source.report.connect ((value) => { accept (value); });
            }
            public void watch_self () {
                report.connect ((value) => { accept (value); });
            }
            private void accept (int value) { received = value + offset; }
        }
        private int received;
        int main () {
            Channel? observer = new Channel ();
            var source = new Channel ();
            var handle = observer.watch (source);
            observer = null;
            source.report (40);
            source.disconnect (handle);
            if (received != 42) return 1;
            source.watch_self ();
            source.report (41);
            return received == 43 ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "signal_closure_receiver"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_list_remove(directory, hosted):
    source = fixture(directory, "list_remove.vala", """
        class Marker : GLib.Object {}
        int main () {
            var list = new GLib.List<Marker> ();
            Marker? first = new Marker ();
            Marker? second = new Marker ();
            Marker missing = new Marker ();
            GLib.WeakRef weak_second = GLib.WeakRef (second);
            list.append (first);
            list.append (second);
            list.append (second);
            list.remove (missing);
            if (list.length () != 3) return 1;
            list.remove (first);
            list.remove (second);
            if (list.length () != 1 || list.data != second) return 2;
            list.remove (second);
            second = null;
            if (weak_second.get () != null || list != null) return 3;
            var numbers = new GLib.SList<int> ();
            numbers.append (1);
            numbers.append (2);
            numbers.append (42);
            numbers.remove (2);
            numbers.remove (1);
            return numbers.data;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "list_remove"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_generic_array_steal(directory, hosted):
    source = fixture(directory, "generic_array_steal.vala", """
        class Marker : GLib.Object {
            public int number = 39;
        }
        int main () {
            var words = new GLib.GenericArray<string> ();
            string[] empty = words.steal ();
            if (empty.length != 0) return 1;
            words.add ("first");
            words.add ("second");
            string[] moved = words.steal ();
            words.add ("replacement");
            if (moved.length != 2 || moved[0] != "first" || moved[1] != "second" ||
                words.length != 1 || words[0] != "replacement") return 2;
            var numbers = new GLib.GenericArray<int> ();
            numbers.add (-1);
            numbers.add (4);
            int[] packed = numbers.steal ();
            if (numbers.length != 0 || packed.length != 2) return 3;
            var objects = new GLib.GenericArray<Marker> ();
            objects.add (new Marker ());
            Marker[] saved = objects.steal ();
            if (objects.length != 0 || saved.length != 1) return 4;
            return saved[0].number + packed[0] + packed[1];
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "generic_array_steal"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_generic_array_sort(directory, hosted):
    source = fixture(directory, "generic_array_sort.vala", """
        public class Ranked : GLib.Object {
            public int rank;
            public Ranked (int rank) { this.rank = rank; }
        }
        int main () {
            var values = new GLib.GenericArray<Ranked> ();
            values.add (new Ranked (4));
            values.add (new Ranked (-2));
            values.add (new Ranked (42));
            int direction = -1;
            values.sort_with_data ((a, b) => direction * (a.rank - b.rank));
            if (values[0].rank != 42 || values[2].rank != -2) return 1;
            values.sort ((a, b) => a.rank - b.rank);
            if (values[0].rank != -2 || values[2].rank != 42) return 2;
            var numbers = new GLib.GenericArray<int> ();
            numbers.add (42);
            numbers.add (-7);
            numbers.add (1);
            numbers.sort ((a, b) => a - b);
            return numbers[0] == -7 && numbers[2] == 42 ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "generic_array_sort"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_class_member_initializer(directory, hosted):
    source = fixture(directory, "class_member_initializer.vala", """
        class TabBase : Object {
            public string name = "base";
            public int number { get; set; }
        }
        class Tab : TabBase {
            public string[] kinds;
            public Tab (int label) { step (label); }
        }
        errordomain BuildError { FAILED }
        class Tracked : Object {
            public Tracked? child;
            ~Tracked () { released++; }
        }
        class Failing : Object {
            public Tracked value;
            public Failing (Tracked argument) throws BuildError {
                throw new BuildError.FAILED ("failed");
            }
        }
        int released;
        int order;
        int step (int digit) {
            order = order * 10 + digit;
            return digit;
        }
        string title () {
            step (2);
            return "Images";
        }
        Tracked fail_initializer () throws BuildError {
            throw new BuildError.FAILED ("failed");
        }
        int main () {
            Tab[] tabs = { new Tab (step (1)) {
                name = title (), kinds = {"Gif", "Image"}, number = step (3), name = "Ready",
            } };
            Tab tab = tabs[0];
            if (order != 1231 || tab.name != "Ready" || tab.kinds.length != 2 || tab.kinds[1] != "Image")
                return 1;
            try {
                new Failing (new Tracked ()) { value = new Tracked () };
                return 2;
            } catch (BuildError e) {
                if (released != 2) return 3;
            }
            try {
                new Failing (new Tracked ()) {
                    value = new Tracked (), value = new Tracked (), value = new Tracked (),
                    value = new Tracked (), value = new Tracked (), value = new Tracked (),
                    value = new Tracked (), value = new Tracked (), value = new Tracked (),
                    value = new Tracked () {
                        child = new Tracked (), child = new Tracked (), child = new Tracked (),
                        child = new Tracked (), child = new Tracked (), child = new Tracked (),
                        child = new Tracked (), child = new Tracked (), child = new Tracked (),
                        child = fail_initializer (),
                    },
                };
                return 4;
            } catch (BuildError e) {
                if (released != 21) return 5;
            }
            return tab.number + 39;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "class_member_initializer"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_object_constructor_prelude(directory, hosted):
    source = fixture(directory, "object_constructor_prelude.vala", """
        public class Constructed : GLib.Object {
            public string label { get; construct; }
            public int length { get; private set; }
            public Constructed (string text) {
                if (text == "none") return;
                string clean = text.strip ();
                while (clean.has_prefix ("!")) { clean = clean.substring (1); }
                Object (label: clean);
                length = clean.length;
            }
        }
        int main () {
            var value = new Constructed ("  !!ok  ");
            if (value.label != "ok" || value.length != 2) return 1;
            return new Constructed ("none") == null ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "object_constructor_prelude"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_instance_type(directory, hosted):
    source = fixture(directory, "native_instance_type.vala", """
        class Marker : Object {}
        Type type_of (Object value) { return value.get_type (); }
        int main () {
            Type derived = type_of (new Marker ());
            return derived == typeof (Marker) && derived.is_a (typeof (Object)) ? 42 : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_instance_type"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_weak_references(directory, hosted):
    source = """
        int released;
        delegate int Probe ();
        class WeakTarget : GLib.Object {
            public int answer = 42;
            ~WeakTarget () { released++; }
        }
        class Observer : GLib.Object {
            public weak int number;
            public weak WeakTarget? field;
            public weak WeakTarget? borrowed { get; set; }
            public weak WeakTarget? retained { owned get; set; }
            public weak WeakTarget? observe (unowned WeakTarget? target) {
                field = target;
                borrowed = target;
                retained = target;
                return borrowed;
            }
        }
        int main () {
            var observer = new Observer ();
            WeakTarget? owner = new WeakTarget ();
            weak WeakTarget? alias = observer.observe (owner);
            Probe probe = () => alias == null ? 0 : alias.answer;
            observer.number = probe ();
            if (observer.number != 42 || observer.field != owner) return 1;
            WeakTarget? hold = observer.retained;
            owner = null;
            if (released != 0 || hold.answer != 42 || observer.borrowed != hold) return 2;
            hold = null;
            if (released != 1 || alias == null || observer.field == null || observer.borrowed == null) return 3;
            return observer.number;
        }
    """
    for profile in ("gobject", "posix"):
        program = source if profile == "gobject" else source.replace(" : GLib.Object", "")
        path = fixture(directory, "weak_references_" + profile + ".vala", program)
        command = (CFABRIC, "--profile=" + profile)
        expect(run(*command, path), code=42)
        expect(run(*command, path, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        if hosted:
            executable = path.with_suffix("")
            expect(run(*command, "-o", executable, path))
            expect(run(executable), code=42)

    for body, diagnostic in (
        ("void take (weak Object value) {} void main () {}", "use 'unowned' for a borrowed parameter"),
        ("void main () { weak Object target = new Object (); }", "owning destination"),
    ):
        result = run(CFABRIC, "--lang=vala", "--emit-only", "-e", body)
        expect(result, code=1)
        assert diagnostic in result.stderr, result.stderr


def test_native_weakref(directory, hosted):
    source = fixture(directory, "native_weakref.vala", """
        public class Observed : GLib.Object { }
        delegate GLib.Object? Probe ();
        Probe observe (Observed object) {
            GLib.WeakRef reference = GLib.WeakRef (object);
            GLib.WeakRef duplicate = reference;
            reference.set (null);
            return () => duplicate.get ();
        }
        int main () {
            Observed? object = new Observed ();
            Probe probe = observe (object);
            if (probe () != object) return 1;
            object = null;
            return probe () == null ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_weakref"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_floating_variants(directory, hosted):
    source = fixture(directory, "floating_variants.vala", """
        int main () {
            var builder = new VariantBuilder (new VariantType ("as"));
            builder.add_value (new Variant.string ("ready"));
            var value = builder.end ();
            if (value.is_floating ()) return 1;
            if (value.get_child_value (0).get_string () != "ready") return 2;
            var dict = new VariantDict (null);
            return dict.end ().is_floating () ? 3 : 42;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "floating_variants"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_gtk_key_constants(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gtk4").returncode:
        return
    source = fixture(directory, "native_gtk_key_constants.vala", """
        const uint STOP = Gdk.Key.Escape;
        int main () {
            switch (STOP) {
            case Gdk.Key.Escape:
                return Gdk.Key.@0 == 48 && STOP == 0xff1b ? 42 : 1;
            default:
                return 2;
            }
        }
    """)
    args = (CFABRIC, "--pkg", "gtk4")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_gtk_key_constants"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_gtk_records(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gtk4").returncode:
        return
    color_button = ""
    if run("pkg-config", "--atleast-version=4.10", "gtk4").returncode == 0:
        color_button = """
            float red_channel (Gdk.RGBA color) { return color.red; }
            public float color_button_red (Gtk.ColorDialogButton button) {
                return red_channel (button.get_rgba ());
            }
        """
    source = fixture(directory, "native_gtk_records.vala", color_button + """
        int alias_width (Gdk.Rectangle? rectangle) { return rectangle.width; }
        int main () {
            var color = Gdk.RGBA ();
            if (!color.parse ("#ff0000") || color.red != 1.0f || color.green != 0.0f || color.alpha != 1.0f)
                return 1;
            var rect = Graphene.Rect ();
            rect.origin.x = 2.0f;
            rect.origin.y = 3.0f;
            rect.size.width = 4.0f;
            rect.size.height = 5.0f;
            var point = Graphene.Point () { x = 4.0f, y = 6.0f };
            if (!rect.contains_point (point) || rect.size.height != 5.0f) return 2;
            var buffer = new Gtk.TextBuffer (null);
            buffer.text = "abc";
            Gtk.TextIter first, last;
            buffer.get_bounds (out first, out last);
            if (!first.forward_char ()) return 3;
            if (buffer.get_text (first, last, false) != "bc") return 4;
            Gdk.Rectangle box = {1, 2, 4, 8};
            if (!box.contains_point (2, 3)) return 5;
            return alias_width ({1, 2, 42, 8});
        }
    """)
    args = (CFABRIC, "--pkg", "gtk4")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_gtk_records"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_gtk_properties(directory, hosted):
    if not shutil.which("pkg-config") or run("pkg-config", "--exists", "gtk4").returncode:
        return
    source = fixture(directory, "native_gtk_properties.vala", """
        int main () {
            var buffer = new Gtk.EntryBuffer ();
            buffer.set_text ({65});
            if (buffer.text != "A") return 1;
            buffer.text = "sample";
            if (buffer.get_text () != "sample") return 2;
            var str = new Gtk.StringObject ("complete");
            if (str.get_string () != "complete") return 3;
            var ip = new InetAddress.from_string ("192.0.2.1");
            uint8* bytes = (uint8*) ip.bytes;
            return bytes[0] == 192 ? 42 : 4;
        }
    """)
    args = (CFABRIC, "--pkg", "gtk4", "--pkg", "gio-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_gtk_properties"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_object_pointer_cast(directory, hosted):
    source = fixture(directory, "object_pointer_cast.vala", """
        class Tracker : Object {
            public int number = 42;
        }
        int read (void* data) {
            unowned Tracker tracker = (Tracker) data;
            return tracker.number;
        }
        int main () { return read (new Tracker ()); }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "object_pointer_cast"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_object_data(directory, hosted):
    source = fixture(directory, "object_data.vala", """
        class Owner : GLib.Object {}
        int main () {
            var owner = new Owner ();
            owner.set_data<int> ("number", -1);
            owner.set_data<bool> ("flag", true);
            owner.set_data<string> ("text", "message".dup ());
            Owner? target = new Owner ();
            WeakRef weak = WeakRef (target);
            owner.set_data ("target", target);
            target = null;
            if (owner.get_data<int> ("number") != -1 || !owner.get_data<bool> ("flag") ||
                owner.get_data<string> ("text") != "message" || weak.get () == null) return 1;
            owner.set_data<Owner?> ("target", null);
            if (weak.get () != null) return 2;
            string text = owner.steal_data<string> ("text");
            return text == "message" && owner.get_data<string?> ("text") == null ? 42 : 3;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "object_data"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_property_binding(directory, hosted):
    source = fixture(directory, "native_property_binding.vala", """
        class SourceWidget : GLib.Object {
            public bool active { get; set; }
        }
        class DestinationWidget : GLib.Object {
            public int count { get; set; }
        }
        int main () {
            var source = new SourceWidget ();
            var target = new DestinationWidget ();
            int notifications = 0;
            source.bind_property ("active", target, "count", BindingFlags.SYNC_CREATE,
                (binding, from, ref to) => {
                    notifications++;
                    to.set_int (from.get_boolean () ? 42 : 0);
                    return true;
                });
            source.active = true;
            return notifications == 2 ? target.count : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_property_binding"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_borrowed_property_getters(directory, hosted):
    source = fixture(directory, "borrowed_property_getters.vala", """
        class Settings : Object { public string label = "nested"; }
        class Holder : Object {
            private Settings settings = new Settings ();
            public Settings selection { get; private set; default = new Settings (); }
            public string selected { get { return selection.label; } }
            private string? fallback;
            public string conditional { get { return label.length > 0 ? label : "empty"; } }
            public string coalesced { get { return fallback ?? label; } }
            public string nested { get { return settings.label; } }
            public Object child { get; set; }
            private string[] paths = {"track"};
            public string? path { get { return paths[0]; } }
            public Object forwarded { get { return child; } }
            public string label { get; set; default = "known"; }
            public string name { get { return label; } }
            public Holder () { child = new Object (); }
        }
        int main () {
            var holder = new Holder ();
            unowned Object? borrowed = holder.forwarded;
            unowned string name = holder.name;
            WeakRef weak = WeakRef (borrowed);
            if (borrowed != holder.child || name != "known" || holder.path != "track" ||
                holder.nested != "nested" || holder.selected != "nested" ||
                holder.conditional != "known" || holder.coalesced != "known") return 1;
            {
                Value stored = Value (typeof (Object));
                holder.get_property ("forwarded", ref stored);
                holder.child = new Object ();
                if (weak.get () == null) return 2;
            }
            return weak.get () == null ? 42 : 3;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "borrowed_property_getters"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_implicit_gvalue(directory, hosted):
    source = fixture(directory, "implicit_gvalue.vala", """
        class Target : Object {
            public string label { get; set; }
        }
        int check (Value? number) { return number.get_int (); }
        int main () {
            Target target = new Target ();
            target.set_property ("label", "value".dup ());
            if (target.label != "value") return 1;
            Value enabled = true;
            return enabled.get_boolean () ? check (42) : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "implicit_gvalue"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_gvalue_dup_object(directory, hosted):
    source = fixture(directory, "native_gvalue_dup_object.vala", """
        class Result : Object { public int count = 42; }
        Object duplicate () {
            Value value = Value (typeof (Object));
            value.set_object (new Result ());
            return value.dup_object ();
        }
        int main () { return ((Result) duplicate ()).count; }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    env = {**os.environ, "G_DEBUG": "fatal-warnings"}
    expect(run(*args, source, env=env), code=42)
    if hosted:
        executable = directory / "native_gvalue_dup_object"
        expect(run(*args, "-o", executable, source))
        expect(run(executable, env=env), code=42)


def test_native_gvalue(directory, hosted):
    source = fixture(directory, "native_gvalue.vala", """
        public class Named : GLib.Object {
            public string label { get; set; }
        }
        int main () {
            var original = new Named ();
            original.label = "before";
            var value = GLib.Value (typeof (string));
            original.get_property ("label", ref value);
            GLib.Value snapshot = value;
            original.label = "after";
            original.get_property ("label", ref value);
            var copy = new Named ();
            copy.set_property ("label", snapshot);
            if (copy.label != "before") return 1;
            snapshot = value;
            snapshot = snapshot;
            copy.set_property ("label", snapshot);
            return copy.label == "after" ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_gvalue"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_get_native_object_class(directory, hosted):
    source = fixture(directory, "native_object_class.vala", """
        public class NativeNamed : GLib.Object {
            public string label { get; set; }
        }
        int main () {
            var value = new NativeNamed ();
            unowned GLib.ObjectClass klass = value.get_class ();
            unowned GLib.ParamSpec? info = klass.find_property ("label");
            return info != null && info.value_type == typeof (string) ? 42 : 1;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_object_class"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_param_spec_fields(directory, hosted):
    source = fixture(directory, "param_spec_fields.vala", """
        int main () {
            const GLib.ParamFlags RW = GLib.ParamFlags.READABLE | GLib.ParamFlags.WRITABLE;
            GLib.ParamSpec spec = new GLib.ParamSpecInt ("count", "Count", "Count",
                                                         0, 100, 42, RW);
            if ((spec.flags & RW) != RW || spec.value_type != typeof (int)) return 1;
            return spec.name == "count" ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "gobject-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "param_spec_fields"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_native_properties(directory, hosted):
    source = fixture(directory, "native_properties.vala", """
        int check () throws GLib.Error {
            GLib.FileIOStream stream;
            var file = GLib.File.new_tmp ("cfabric-native-property-XXXXXX", out stream);
            GLib.FileUtils.unlink (file.get_path ());
            GLib.OutputStream output = stream.output_stream;
            if (output == null) return 1;
            size_t written;
            output.write_all ("test".data, out written);
            string name = new GLib.SimpleAction ("label", null).name;
            if (name != "label") return 4;
            var socket = new GLib.Socket (GLib.SocketFamily.IPV4, GLib.SocketType.STREAM,
                                          GLib.SocketProtocol.TCP);
            socket.blocking = false;
            return !socket.blocking && written == 4 ? 42 : 2;
        }
        int main () {
            try { return check (); } catch (GLib.Error e) { return 3; }
        }
    """)
    args = (CFABRIC, "--pkg", "gio-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "native_properties"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_byte_array_string_cast(directory, hosted):
    source = fixture(directory, "byte_array_string_cast.vala", """
        uint8[] payload () { return {97, 206, 187, 0, 98}; }
        int main () {
            uint8[] bytes = payload ();
            unowned string view = (string) bytes;
            string copy = (string) bytes;
            bytes[0] = 98;
            if (view != "bλ" || copy != "aλ") return 1;
            return (string) payload () == "aλ" ? 42 : 2;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "byte_array_string_cast"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_byte_array_fields(directory, hosted):
    source = fixture(directory, "byte_array_fields.vala", """
        GLib.ByteArray bytes () {
            var value = new GLib.ByteArray ();
            value.append ("aλ".data);
            return value;
        }
        int main () {
            var value = bytes ();
            if (value.len != 3 || value.data[1] != 206) return 1;
            uint8[] snapshot = bytes ().data;
            return snapshot.length == 3 && snapshot[2] == 187 ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "byte_array_fields"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_data_views(directory, hosted):
    source = fixture(directory, "data_views.vala", """
        GLib.GenericArray<string> strings () {
            var values = new GLib.GenericArray<string> ();
            values.add ("42");
            return values;
        }
        int main () {
            var values = strings ();
            unowned string[] view = values.data;
            string[] copied = strings ().data;
            if (view.length != 1 || view[0] != "42" || copied[0] != "42") return 1;
            var numbers = new GLib.GenericArray<int> ();
            numbers.add (-1);
            numbers.add (42);
            int[] packed = numbers.data;
            if (packed.length != 2 || packed[0] != -1 || packed[1] != 42) return 2;
            uint8[] bytes = "%s".printf ("aλ").data;
            return bytes.length == 3 && bytes[0] == 97 && bytes[1] == 206 && bytes[2] == 187 ? 42 : 3;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "data_views"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_glib_constants(directory):
    source = fixture(directory, "glib_constants.vala", """
        const string PATH = "top" + Path.DIR_SEPARATOR_S + "child";
        int main () {
            if (Source.REMOVE || !GLib.Source.CONTINUE) return 1;
            GLib.TimeSpan delay = 30 * TimeSpan.SECOND;
            if (delay != 30000000L || TimeSpan.DAY != 24 * GLib.TimeSpan.HOUR) return 2;
            return PATH == "top/child" && GLib.Path.DIR_SEPARATOR == '/' &&
                   Path.SEARCHPATH_SEPARATOR_S == ":" && GLib.Path.SEARCHPATH_SEPARATOR == ':' ? 42 : 2;
        }
    """)
    expect(run(CFABRIC, source), code=42)


def test_large_object(directory, hosted):
    if not hosted or platform.machine() not in ("arm64", "aarch64"):
        return
    body = "value = ((value * 3) ^ 1) & 255;\n" * 100
    fillers = "\n".join(f"public int filler_{i} (int value) {{ {body} return value; }}"
                        for i in range(90))
    source = fixture(directory, "large_object.vala", f"""
        class Bucket {{
            public int value;
        }}
        int front (int value) {{
            var bucket = new Bucket ();
            bucket.value = back (value);
            return bucket.value;
        }}
        {fillers}
        int back (int value) requires (value > 0) {{ return value * 2; }}
        int main () {{ return front (21); }}
    """)
    obj = directory / "large_object.o"
    executable = directory / "large_object"
    expect(run(CFABRIC, "--profile=posix", "-O0", "-c", "-o", obj, source))
    expect(run("cc", "-o", executable, obj))
    expect(run(executable), code=42)


def test_large_arm64_relocation_space(directory, hosted):
    if not hosted or platform.machine() not in ("arm64", "aarch64"):
        return
    calls = "getpid ();\n" * 460
    functions = "\n".join(f"public void filler_{i} () {{ {calls} }}" for i in range(150))
    source = fixture(directory, "many_relocations.vala", functions + """
        int main () { filler_149 (); return 42; }
    """)
    obj = directory / "many_relocations.o"
    executable = directory / "many_relocations"
    args = (CFABRIC, "--profile=posix", "-c", "-o", obj, source)
    env = {**os.environ, "CF_GROW_BUFFERS": "0"}
    limited = run(*args, env=env)
    assert limited.returncode == 1 and "too many ARM64 relocations (use --grow-buffers)" in limited.stderr, limited
    expect(run(CFABRIC, "--grow-buffers", *args[1:]))
    expect(run("cc", "-o", executable, obj))
    expect(run(executable), code=42)


def test_large_label_space(directory, hosted):
    if not hosted:
        return
    branch = "if (value < 0) {} else {}\n" * 230
    functions = "\n".join(f"public int filler_{i} (int value) {{ {branch} return value; }}"
                          for i in range(150))
    source = fixture(directory, "many_labels.vala", functions + """
        int main () { return filler_149 (42); }
    """)
    obj = directory / "many_labels.o"
    executable = directory / "many_labels"
    env = {**os.environ, "CF_GROW_BUFFERS": "0"}
    limited = run(CFABRIC, "--profile=posix", "-c", "-o", obj, source, env=env)
    assert limited.returncode == 1 and "label table overflow (use --grow-buffers)" in limited.stderr, limited
    expect(run(CFABRIC, "--profile=posix", "--grow-buffers", "-c", "-o", obj, source))
    expect(run("cc", "-o", executable, obj))
    expect(run(executable), code=42)


def test_substring(directory, hosted):
    source = fixture(directory, "substring.vala", """
        int main () {
            string word = "aλbc";
            if (word.substring (1, 2) != "λ" || word.substring (-2) != "bc") return 1;
            if (word.slice (1, -1) != "λb" || word[1:-1] != "λb") return 2;
            if (word[:1] != "a" || word[3:] != "bc" || word.substring (5) != "") return 3;
            return 42;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "substring"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_string_search(directory, hosted):
    source = fixture(directory, "string_search.vala", """
        int main () {
            string text = "aλbλ";
            if (!text.contains ("λb") || text.contains ("absent")) return 1;
            if (text.index_of ("λ") != 1 || text.index_of ("λ", 3) != 4 ||
                text.last_index_of ("λ") != 4 || text.index_of ("x") != -1) return 2;
            unichar lambda = 955;
            if (text.index_of_char (lambda) != 1 || text.last_index_of_char (lambda) != 4 ||
                text.index_of_char (lambda, 3) != 4) return 3;
            return 42;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "string_search"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_joinv(directory, hosted):
    source = fixture(directory, "joinv.vala", """
        int main () {
            string?[] values = {"first", null, "last", "extra"};
            if (string.joinv ("/", values[0:3]) != "first//last") return 1;
            if (string.joinv (null, values[0:3]) != "firstlast") return 2;
            if (string.joinv ("/", null) != "" || string.joinv ("/", values[0:0]) != "") return 3;
            return 42;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "joinv"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_string_replace(directory, hosted):
    source = fixture(directory, "string_replace.vala", r"""
        int main () {
            string original = "a.λ..";
            if (original.replace (".", "\\1") != "a\\1λ\\1\\1") return 1;
            if (original.replace ("", "!") != original || original.replace ("a", "a") != original ||
                "".replace ("a", "b") != "") return 2;
            if ("ababab".replace ("ab", "") != "" || original.replace ("λ", "B") != "a.B..") return 3;
            return 42;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "string_replace"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_string_trim(directory, hosted):
    source = fixture(directory, "string_trim.vala", """
        int main () {
            string original = " \\tHello\\r\\n";
            if (original.strip () != "Hello" || original.chomp () != " \\tHello" ||
                original.chug () != "Hello\\r\\n" || original != " \\tHello\\r\\n") return 1;
            return ("%s".printf ("  \\n")).strip () == "" ? 42 : 2;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "string_trim"
        expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, source))
        expect(run(executable), code=42)


def test_floating_parsing(directory, hosted):
    source = fixture(directory, "floating_parsing.vala", """
        string amount () { return "21.25MiB"; }
        int main () {
            double value = double.parse (amount ());
            float number = float.parse ("20.75");
            if (value != 21.25 || number != 20.75f || double.parse ("missing") != 0.0) return 1;
            return (int) (value + number);
        }
    """)
    for profile in ((), ("--profile=posix",)):
        expect(run(CFABRIC, *profile, source), code=42)
        if hosted:
            executable = directory / "floating_parsing"
            expect(run(CFABRIC, *profile, "-o", executable, source))
            expect(run(executable), code=42)


def test_integer_parsing(directory, hosted):
    source = fixture(directory, "integer_parsing.vala", """
        int main () {
            int value;
            if (!int.try_parse ("-42", out value) || value != -42) return 1;
            if (int.try_parse ("2147483648", out value) || value != int.MAX) return 2;
            if (int.try_parse ("") || int.try_parse ("abc")) return 3;
            string text = "42px";
            unowned string rest;
            if (int.try_parse (text, out value, out rest) || value != 42 || rest != "px") return 4;
            int64 wide;
            if (!int64.try_parse ("ff", out wide, null, 16) || wide != 255) return 5;
            if (uint64.try_parse ("18446744073709551616")) return 6;
            uint64 limit = uint64.parse ("ffffffffffffffff", 16);
            return limit == uint64.MAX ? int.parse ("42 items") : 7;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "integer_parsing"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_conditional_structs(directory, hosted):
    source = fixture(directory, "conditional_structs.vala", """
        struct Entry { public string label; }
        static int calls;
        Entry make () {
            calls++;
            return Entry () { label = "later".dup () };
        }
        Entry choose (bool first, Entry source) { return first ? source : make (); }
        int main () {
            Entry original = Entry () { label = "before".dup () };
            Entry first = choose (true, original);
            original.label = "changed";
            if (calls != 0 || first.label != "before") return 1;
            return choose (false, original).label == "later" && calls == 1 ? 42 : 2;
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "conditional_structs"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_conditional_arrays(directory, hosted):
    source = fixture(directory, "conditional_arrays.vala", """
        string[] choose (bool left, string[] source) {
            return left ? source : new string[] {};
        }
        int main () {
            string[] original = {"first", "second"};
            string[] copied = choose (true, original);
            copied[0] = "changed";
            if (original[0] != "first" || copied.length != 2 || choose (false, original).length != 0)
                return 1;
            unowned string[] view = copied.length == 2 ? original : copied;
            original[0] = "updated";
            return view[0] == "updated" ? 42 : 2;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "conditional_arrays"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_constant_arrays(directory, hosted):
    source = fixture(directory, "constant_arrays.vala", """
        class Keywords {
            private const string PREFIX = "op";
            private const string[] WORDS = {PREFIX + "en", "close"};
            public static unowned string[] words () { return WORDS; }
        }
        const int[,] VALUES = {{11, 12}, {19, 20}};
        const int[] EMPTY = {};
        int main () {
            unowned string[] words = Keywords.words ();
            if (words.length != 2 || words[0] != "open" || words[1] != "close" || EMPTY.length != 0)
                return 1;
            string[] copy = words;
            copy[0] = "changed";
            if (words[0] != "open") return 2;
            return VALUES[0, 1] + VALUES[1, 0] + VALUES[0, 0];
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "constant_arrays"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_array_copy_method(directory, hosted):
    source = fixture(directory, "array_copy_method.vala", """
        string[] make_words () { return {"answer", "other"}; }
        int main () {
            int[] original = {0, 42};
            int[] copy = original.copy ();
            original[1] = 0;
            string[] words = make_words ().copy ();
            return words[0] == "answer" ? copy[1] : 1;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "array_copy_method"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_nullable_member_access(directory, hosted):
    source = fixture(directory, "nullable_member_access.vala", """
        delegate int Lookup (int n);
        class Item {
            public Item? next;
            public Lookup? lookup;
            public int count { get; set; }
            public Item? sibling (int n) { return n == 1 ? next : null; }
            public void touch (int n) { count += n; }
        }
        Item? make_item () {
            var item = new Item ();
            item.next = new Item ();
            item.next.count = 40;
            item.next.lookup = n => n;
            return item;
        }
        int main () {
            Item? item = null;
            int calls = 0;
            Item? missing = item?.sibling (++calls);
            item?.touch (++calls);
            int? absent = item?.count;
            int? absent_call = item?.lookup (++calls);
            if (missing != null || absent != null || absent_call != null || calls != 0) return 1;
            item = make_item ();
            unowned Item? borrowed = item?.next;
            if (borrowed == null || borrowed.count != 40) return 2;
            Item? child = make_item ()?.sibling (++calls);
            if (child == null || calls != 1) return 2;
            child?.touch (child?.lookup (++calls) ?? 0);
            return (child?.sibling (1)?.count ?? 0) + (child?.count ?? 3);
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "nullable_member_access"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_pointer_arithmetic(directory, hosted):
    source = fixture(directory, "pointer_arithmetic.vala", """
        int main () {
            uint8[] header = {0, 0, 0, 0, 0, 0};
            uint8* start = (uint8*) header;
            uint8* payload = start + 4;
            *payload = 22;
            if (header[4] != 22 || payload - start != 4) return 1;
            int[] words = {0, 0, 0};
            int* cursor = (int*) words + 2;
            int step = -1;
            cursor += step;
            *cursor = 20;
            cursor++;
            if (words[1] != 20 || *(cursor - 1) != 20 || cursor - (int*) words != 2) return 2;
            return header[4] + words[1];
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "pointer_arithmetic"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_nullable_indices(directory, hosted):
    source = fixture(directory, "nullable_indices.vala", """
        int main () {
            int? index = 1;
            var list = new GenericArray<int> ();
            list.add (0);
            list.add (22);
            int[,] matrix = {{0, 0}, {0, 20}};
            return list[index] + matrix[index, index];
        }
    """)
    args = (CFABRIC, "--pkg", "glib-2.0")
    expect(run(*args, source), code=42)
    if hosted:
        executable = directory / "nullable_indices"
        expect(run(*args, "-o", executable, source))
        expect(run(executable), code=42)


def test_multidimensional_arrays(directory, hosted):
    source = fixture(directory, "multidimensional.vala", """
        int[,] replace (int[,] input, ref int[,] changed, out int[,] output) {
            changed = {{3}, {4}};
            output = {{5, 6, 7}};
            return input;
        }
        int main (string[] args) {
            var cube = new int[2, args.length + 1, 3];
            cube[1, 0, 2] = 15;
            int[,] matrix = new int[,] {{1, 2, 3}, {4, 5, 6}};
            int[,] changed = null;
            int[,] output;
            var copy = replace (matrix, ref changed, out output);
            matrix[1, 2] = 0;
            if (cube.length[0] != 2 || cube.length[2] != 3 ||
                copy.length[0] != 2 || copy.length[1] != 3 ||
                changed.length[0] != 2 || changed.length[1] != 1 ||
                output.length[0] != 1 || output.length[1] != 3) return 1;
            int sum = 0;
            foreach (int item in copy) sum += item;
            return sum + cube[1, 0, 2] + output[0, 1];
        }
    """)
    managed = fixture(directory, "managed_multidimensional.vala", """
        class MatrixToken {
            public static int closed;
            public int value;
            public MatrixToken (int n) { value = n; }
            ~MatrixToken () { closed++; }
        }
        struct MatrixOwner { public MatrixToken?[,] values; }
        int main () {
            {
                var owner = MatrixOwner ();
                owner.values = {{new MatrixToken (20), null}, {null, new MatrixToken (22)}};
                var copy = owner;
                MatrixToken?[,] moved = (owned)owner.values;
                if (owner.values != null || owner.values.length[0] != 0 ||
                    owner.values.length[1] != 0 || moved.length[1] != 2) return 1;
                moved[1, 1] = null;
                if (MatrixToken.closed != 0 || copy.values[1, 1].value != 22) return 2;
                copy.values = new MatrixToken?[1, 3];
                if (MatrixToken.closed != 1 || moved[0, 0].value != 20) return 3;
            }
            return MatrixToken.closed == 2 ? 42 : 4;
        }
    """)
    for profile in ("posix", "gobject"):
        for extra in ({}, {"CF_NO_OPT": "1"}):
            env = {**os.environ, "MallocScribble": "1", **extra}
            for path in (source, managed):
                expect(run(CFABRIC, f"--profile={profile}", path, env=env), code=42)

    valac = shutil.which("valac")
    if valac:
        executable = directory / "multidimensional_reference"
        expect(run(valac, "--profile=posix", "--directory", directory, "-o", executable, source, cwd=directory))
        expect(run(executable), code=42)

    for code, diagnostic in (
        ("int[,] a = {{1, 2}, {3}};", "must be rectangular"),
        ("int[,] a = new int[2, 2]; int n = a[1];", "requires 2 indices"),
        ("int[,] a = new int[2, 2]; int n = a.length[2];", "dimension in range"),
    ):
        result = run(CFABRIC, "--profile=posix", "--emit-only", "--lang=vala", "-e", f"void main () {{ {code} }}")
        assert result.returncode == 1 and diagnostic in result.stderr, result.stderr

    for code in (
        "int[,] a = {{1, 2}, {3, 4}}; return a[0, args.length + 1];",
        "int[,] a = new int[50000 * args.length, 50000]; return a.length[0];",
    ):
        snippet = f"int main (string[] args) {{ {code} }}"
        result = run(CFABRIC, "--profile=posix", "--lang=vala", "-e", snippet)
        assert result.returncode == -signal.SIGABRT, result
    expect(run(CFABRIC, "--profile=posix", "--lang=vala", "-e", """
        int main () {
            int[,] matrix = new int[3000, 3000];
            matrix[2999, 2999] = 42;
            return matrix[2999, 2999];
        }
    """), code=42)

    if hosted:
        bridge = fixture(directory, "multidimensional_native.c", """
            #include <stdlib.h>
            int *native_matrix(const int *data, int rows, int cols, int *out_rows, int *out_cols) {
                if (rows != 2 || cols != 3 || data[5] != 9) return NULL;
                int *copy = calloc(3, sizeof(int));
                if (!copy) return NULL;
                copy[2] = 42;
                *out_rows = 3;
                *out_cols = 1;
                return copy;
            }
        """)
        consumer = fixture(directory, "multidimensional_native.vala", """
            extern int[,] native_matrix (int[,] input);
            int main () {
                var output = native_matrix ({{1, 2, 3}, {4, 5, 9}});
                return output.length[0] == 3 && output.length[1] == 1 ? output[2, 0] : 1;
            }
        """)
        obj = directory / "multidimensional_native.o"
        executable = directory / "multidimensional_native"
        expect(run("cc", "-c", bridge, "-o", obj))
        expect(run(CFABRIC, "--profile=posix", "-o", executable, consumer, obj))
        expect(run(executable), code=42)


def test_checked_multidimensional_arrays():
    if platform.machine() not in ("arm64", "aarch64", "x86_64", "AMD64"):
        return
    flags = (CFABRIC, "--profile=posix", "--checked-views", "--lang=vala")
    source = """
        int plus_one (int value) { return value + 1; }
        int main () {
            int[,] matrix = {{7, 8}, {9, 10}};
            unowned int[,] view = matrix;
            int sum = view[0, 0] - 3;
            foreach (int value in view) {
                sum = sum + plus_one (value);
            }
            return sum;
        }
    """
    env = dict(os.environ)
    env.pop("CF_NO_OPT", None)
    expect(run(*flags, "-e", source, env=env), code=42)
    optimized = run(*flags, "--emit-only", "--netlist", "-e", source, env=env)
    expect(optimized)
    netlist = optimized.stderr.split("=== IP Core: main ", 1)[1]
    assert "CORE_CALL" not in netlist and "EXTERN_CALL" not in netlist, netlist
    expect(run(*flags, "-e", source, env={**env, "CF_NO_OPT": "1"}), code=42)
    guarded = run(*flags, "--emit-only", "--netlist", "-e", """
        int at (int[,] matrix, int row, int col) { return matrix[row, col]; }
        int main () { int[,] matrix = {{42}}; return at (matrix, 0, 0); }
    """, env=env)
    expect(guarded)
    assert guarded.stderr.count("extern=abort") == 1, guarded.stderr

    for invalid in (
        source.replace("int sum = view", "matrix[0, 0] = 3; int sum = view"),
        source.replace("sum = sum +", "matrix = new int[3, 2]; sum = sum +"),
    ):
        result = run(*flags, "--emit-only", "-e", invalid)
        assert result.returncode == 1 and "conflicts with a live unowned view" in result.stderr, result.stderr


def test_defaults_after_outputs(directory, hosted):
    source = fixture(directory, "defaults_after_outputs.vala", """
        int stored = 20;
        int snapshot () { return stored; }

        void set (out int value, int first = snapshot (), int second = snapshot ()) {
            value = first + second + 2;
        }

        int main () {
            set (out stored);
            return stored;
        }
    """)
    result = run(CFABRIC, source)
    expect(result, code=42)
    assert not result.stderr, result.stderr
    if hosted:
        executable = directory / "defaults_after_outputs"
        result = run(CFABRIC, "-o", executable, source)
        expect(result)
        assert not result.stderr, result.stderr
        expect(run(executable), code=42)


def test_constant_struct_arrays(directory, hosted):
    source = fixture(directory, "constant_struct_arrays.vala", """
        struct Entry { unowned string name; int priority; }
        const Entry[] entries = { {"base", 20}, {"helper", 22} };
        int main () {
            if (entries.length != 2 || entries[1].name != "helper") return 1;
            int sum = 0;
            foreach (Entry entry in entries) sum += entry.priority;
            return sum;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "constant_struct_arrays"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)


def test_unicode_escapes(directory, hosted):
    source = fixture(directory, "unicode_escapes.vala", r"""
        const string LABEL = "\u00e9\u2026a";
        int main () {
            unichar mark = '\u2026';
            int count = 42;
            string title = @"caf\u00e9\u2026$count";
            if (LABEL != "é…a" || title != "café…42" || mark != 0x2026) return 1;
            return count;
        }
    """)
    expect(run(CFABRIC, source), code=42)
    if hosted:
        executable = directory / "unicode_escapes"
        expect(run(CFABRIC, "-o", executable, source))
        expect(run(executable), code=42)
    for escaped, diagnostic in [(r"\u42", "incomplete Unicode escape"),
                                (r"\uD800", "cannot encode a surrogate")]:
        invalid = fixture(directory, "bad_unicode_escape.vala", f'void main () {{ print ("{escaped}"); }}')
        result = run(CFABRIC, invalid)
        assert result.returncode == 1 and diagnostic in result.stderr, result


def test_hex_escapes(directory):
    source = fixture(directory, "hex_escapes.vala", r"""
        const string sentinel = "\xEF\xBF\xBC";
        int main () { return sentinel == "￼" && '\x00041' == 'A' ? 42 : 1; }
    """)
    expect(run(CFABRIC, source), code=42)
    invalid = fixture(directory, "bad_hex_escape.vala", r'void main () { print ("\x4142"); }')
    result = run(CFABRIC, invalid)
    assert result.returncode == 1 and "hex escape sequence out of range" in result.stderr, result


def test_local_functions(directory, hosted):
    source = fixture(directory, "local_functions.vala", """
        delegate int Reader (int n);
        int global_read () { return 1; }
        class LocalCounter {
            int seed = 12;
            public int run () {
                int current = seed;
                static int twice (int n) { return n * 2; }
                int add (int n = 2) { current += n; return twice (current); }
                int step (int n) {
                    int nested () { return add (n); }
                    return nested ();
                }
                if (add () != 28) return 1;
                Reader callback = step;
                if (callback (3) != 34) return 2;
                var alias = add;
                if (alias () != 38) return 3;
                int sum (int[] values, out int total) {
                    total = values[0] + values[1] + seed;
                    return total;
                }
                int[] values = { 2, 3 };
                int total;
                if (sum (values, out total) != 17 || total != 17) return 4;
                int global_read () { return 7; }
                if (global_read () != 7) return 5;
                step = (n) => current + n;
                return step (23);
            }
        }
        int main () {
            var counter = new LocalCounter ();
            return counter.run ();
        }
    """)
    for profile in ("gobject", "posix"):
        command = (CFABRIC, "--profile=" + profile)
        expect(run(*command, source), code=42)
        expect(run(*command, source, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        if hosted:
            executable = directory / ("local_functions_" + profile)
            expect(run(*command, "-o", executable, source))
            expect(run(executable), code=42)

    for body, diagnostic in (
        ("return later (); int later () { return 42; }", "unknown function 'later'"),
        ("{ int inner () { return 42; } } return inner ();", "unknown function 'inner'"),
        ("int n = 42; static int inner () { return n; } return inner ();", "cannot capture 'n'"),
    ):
        result = run(CFABRIC, "--lang=vala", "--emit-only", "-e", "int main () { " + body + " }")
        expect(result, code=1)
        assert diagnostic in result.stderr, result.stderr


def test_extern_contracts(directory, hosted):
    source = fixture(directory, "extern_contracts.vala", """
        [CCode (cname = "abs", cheader_filename = "stdlib.h")]
        extern int absolute (int value) requires (value > 0) ensures (result < 2);
        int main () { return absolute (-42); }
    """)
    for profile in ("gobject", "posix"):
        command = (CFABRIC, "--profile=" + profile)
        result = run(*command, source)
        expect(result, code=42)
        assert not result.stderr, result.stderr
        if hosted:
            executable = directory / ("extern_contracts_" + profile)
            expect(run(*command, "-o", executable, source))
            result = run(executable)
            expect(result, code=42)
            assert not result.stderr, result.stderr

    for clause, diagnostic in (
        ("requires (missing > number)", "unknown name 'missing'"),
        ("ensures (result + number)", "condition must be bool"),
    ):
        result = run(CFABRIC, "--lang=vala", "--emit-only", "-e",
                     "extern int unused (int number) " + clause + "; void main () {}")
        expect(result, code=1)
        assert diagnostic in result.stderr, result.stderr

    if shutil.which("pkg-config") and run("pkg-config", "--exists", "gio-2.0").returncode == 0:
        command = (CFABRIC, "--pkg", "gio-2.0", "--lang=vala", "--emit-only", "-e")
        prefix = "extern async int check (int number) requires (number > 0) ensures "
        expect(run(*command, prefix + "(result > 0); void main () {}"))
        result = run(*command, prefix + "(result + number); void main () {}")
        expect(result, code=1)
        assert "condition must be bool" in result.stderr, result.stderr


def test_diagnostic_locations(directory):
    source = fixture(directory, "diagnostic.vala",
                     "void empty (out int value) {\n    value++;\n}\nvoid main () {}\n")
    result = run(CFABRIC, "--emit-only", source)
    expect(result)
    assert f"{source}:2: warning: Vala: possibly unassigned out parameter 'value'" in result.stderr, result.stderr

    bad = fixture(directory, "unknown.vala", "\nint main () { return missing; }\n")
    result = run(CFABRIC, "--emit-only", bad)
    assert result.returncode == 1 and f"{bad}:2: Vala: unknown name 'missing'" in result.stderr, result.stderr

    contract = fixture(directory, "guard.vala",
                       "int checked (int n)\n    requires (n > 0) { return n; }\n")
    caller = fixture(directory, "caller.vala", "int main () { return checked (0); }")
    result = run(CFABRIC, "--emit-only", caller, contract)
    expect(result)
    assert f"{caller}:1: warning: Vala: call to 'checked'" in result.stderr, result.stderr
    assert f"violates its precondition ({contract}:2)" in result.stderr, result.stderr

    binding = fixture(directory, "broken-location.vapi",
                      '\nnamespace Broken { public const string TEXT = "unterminated;\n')
    result = run(CFABRIC, "--emit-only", "--vapidir", directory, "--pkg", binding.stem, caller)
    assert result.returncode == 1 and f"{binding}:2: Vala: unterminated literal" in result.stderr, result.stderr


def main():
    enabled = run(CFABRIC, "--lang=vala", "--emit-only", "-e", "void main () {}")
    disabled = enabled.returncode and "disabled at build time" in enabled.stderr
    test_cli_help(not disabled)
    if disabled:
        print("  [SKIP] Vala frontend disabled")
        return
    expect(enabled)
    test_checked_views()
    test_checked_multidimensional_arrays()
    posix_cli = (CFABRIC, "--profile=posix")
    with tempfile.TemporaryDirectory(prefix="cf-vala-") as tmp:
        directory = Path(tmp)
        hosted = platform.machine() in ("arm64", "aarch64")
        test_source_semantics(directory, hosted)
        test_defaults_after_outputs(directory, hosted)
        test_constant_struct_arrays(directory, hosted)
        test_hex_escapes(directory)
        test_unicode_escapes(directory, hosted)
        test_diagnostic_locations(directory)
        test_regex_literals(directory, hosted)
        test_array_membership(directory, hosted)
        test_custom_indexing(directory, hosted)
        test_local_functions(directory, hosted)
        test_extern_contracts(directory, hosted)
        test_posix_realpath(directory, hosted)
        test_posix_stat(directory, hosted)
        test_flags_membership(directory, hosted)
        test_large_vapi(directory)
        test_native_inherited_property(directory, hosted)
        test_boxed_hash_keys(directory, hosted)
        test_hash_table_iterator(directory, hosted)
        test_hash_collection_foreach(directory, hosted)
        test_hash_collection_foreach_remove(directory, hosted)
        test_native_string_constants(directory, hosted)
        test_native_enum_constants(directory, hosted)
        test_struct_initializers(directory, hosted)
        test_utf8_byte_copy(directory, hosted)
        test_glib_variadic_sentinel(directory, hosted)
        test_native_consuming_calls(directory, hosted)
        test_native_variadic_objects(directory, hosted)
        test_native_variadic_outputs(directory, hosted)
        test_emit_signal_by_name(directory, hosted)
        test_glib_log_macros(directory, hosted)
        test_explicit_c_namespace_prefix(directory, hosted)
        test_native_c_header_bridge(directory, hosted)
        test_native_namespace_prefixes(directory, hosted)
        test_glib_string_comparison(directory, hosted)
        test_glib_string_hash(directory, hosted)
        test_character_methods(directory, hosted)
        test_utf8_character_iteration(directory, hosted)
        test_utf8_character_offsets(directory, hosted)
        test_utf8_struct_append(directory, hosted)
        test_octal_escapes(directory, hosted)
        test_string_membership(directory, hosted)
        test_native_list_results(directory, hosted)
        test_native_list_data(directory, hosted)
        test_json_boxed_ownership(directory, hosted)
        test_posix_bindings(directory, hosted)
        test_namespace_fields(directory, hosted)
        test_main_blocks(directory, hosted)
        test_assertions(directory, hosted)
        test_errors(directory, hosted)
        test_imported_dispatch(directory, hosted)
        test_nullable_values(directory, hosted)
        test_native_sized_input(directory, hosted)
        test_generic_callbacks(directory, hosted)
        test_thread_pool(directory, hosted)
        test_async(directory, hosted)
        test_checked_async(directory)
        test_checked_thread(directory)
        test_owned_async_arrays(directory, hosted)
        test_async_borrowed_compact(directory, hosted)
        test_native_async_strv(directory, hosted)
        test_native_async_gvalue(directory, hosted)
        test_dbus_proxy(directory, hosted)
        test_native_async_progress(directory, hosted)
        test_async_dispatch(directory, hosted)
        test_native_callbacks(directory, hosted)
        test_native_delegate_results(directory)
        test_valac_borrowed_delegate_library(directory)
        test_native_virtual_results(directory)
        test_native_record_values(directory, hosted)
        test_native_struct_values(directory)
        test_native_variadic_methods(directory)
        test_managed_aggregates(directory, hosted)
        test_foreach_protocol(directory, hosted)
        test_unowned_foreach(directory, hosted)
        test_unowned_struct_foreach(directory, hosted)
        test_enum_gtypes(directory, hosted)
        test_signal_results(directory, hosted)
        test_named_signal_handlers(directory, hosted)
        test_signal_disconnection(directory, hosted)
        test_native_notify(directory, hosted)
        test_native_virtual_signal(directory, hosted)
        test_native_nullable_signal_result(directory, hosted)
        test_native_unwrapped_virtual(directory, hosted)
        test_native_boxed_signal(directory, hosted)
        test_native_signal_weakref(directory, hosted)
        test_native_signal_arrays(directory, hosted)
        test_native_signal_string_capture(directory, hosted)
        test_native_signal_connect_object(directory, hosted)
        test_class_fields(directory, hosted)
        test_class_methods(directory, hosted)
        test_class_properties(directory, hosted)
        test_generic_classes(directory, hosted)
        test_generic_inheritance(directory, hosted)
        test_generic_overrides(directory, hosted)
        test_generic_interfaces(directory, hosted)
        test_generic_interface_accessors(directory, hosted)
        test_public_generic_classes(directory, hosted)
        test_public_api(directory, hosted)
        test_exported_delegates(directory, hosted)
        test_exported_variadic(directory)
        test_public_array_returns(directory, hosted)
        test_native_array_lengths(directory, hosted)
        test_native_terminated_arrays(directory, hosted)
        test_inet_address_bytes(directory, hosted)
        test_owned_string_arrays(directory, hosted)
        test_owned_object_arrays(directory, hosted)
        test_owned_record_arrays(directory, hosted)
        test_boxed_value_arrays(directory, hosted)
        test_array_fields(directory, hosted)
        test_array_properties(directory, hosted)
        test_native_strv_properties(directory, hosted)
        test_variadic_strv_property(directory, hosted)
        test_owned_array_arguments(directory, hosted)
        test_array_references(directory, hosted)
        test_numeric_ordering(directory, hosted)
        test_scalar_strings(directory, hosted)
        test_signal_closure_receiver(directory, hosted)
        test_unowned_var_capture(directory, hosted)
        test_nested_signal_capture(directory, hosted)
        test_signal_async_continuation(directory, hosted)
        test_generic_array_sort(directory, hosted)
        test_generic_array_steal(directory, hosted)
        test_list_remove(directory, hosted)
        test_object_constructor_prelude(directory, hosted)
        test_class_member_initializer(directory, hosted)
        test_native_weakref(directory, hosted)
        test_weak_references(directory, hosted)
        test_native_instance_type(directory, hosted)
        test_native_floating_variants(directory, hosted)
        test_native_gvalue(directory, hosted)
        test_native_gvalue_dup_object(directory, hosted)
        test_implicit_gvalue(directory, hosted)
        test_borrowed_property_getters(directory, hosted)
        test_native_property_binding(directory, hosted)
        test_object_data(directory, hosted)
        test_object_pointer_cast(directory, hosted)
        test_native_gtk_properties(directory, hosted)
        test_native_gtk_records(directory, hosted)
        test_native_gtk_key_constants(directory, hosted)
        test_get_native_object_class(directory, hosted)
        test_param_spec_fields(directory, hosted)
        test_native_properties(directory, hosted)
        test_byte_array_string_cast(directory, hosted)
        test_byte_array_fields(directory, hosted)
        test_data_views(directory, hosted)
        test_glib_constants(directory)
        test_large_object(directory, hosted)
        test_large_arm64_relocation_space(directory, hosted)
        test_large_label_space(directory, hosted)
        test_substring(directory, hosted)
        test_string_search(directory, hosted)
        test_joinv(directory, hosted)
        test_string_replace(directory, hosted)
        test_string_trim(directory, hosted)
        test_integer_parsing(directory, hosted)
        test_floating_parsing(directory, hosted)
        test_conditional_arrays(directory, hosted)
        test_conditional_structs(directory, hosted)
        test_constant_arrays(directory, hosted)
        test_multidimensional_arrays(directory, hosted)
        test_nullable_indices(directory, hosted)
        test_pointer_arithmetic(directory, hosted)
        test_nullable_member_access(directory, hosted)
        test_array_copy_method(directory, hosted)
        numeric = fixture(directory, "numeric.vala", NUMERIC)
        formatting = fixture(directory, "formatting.vala", STRING_FORMAT)
        formatted_output = "units 2.5 -7 % | <[new:42]> | 100%\n5 2 1\na!\nb!\n"
        objects = fixture(directory, "objects.vala", OBJECTS)
        optimized = fixture(directory, "optimized.vala", OPTIMIZED)
        posix = fixture(directory, "posix.vala", POSIX)
        conditional = fixture(directory, "conditional.vala", CONDITIONAL)
        expect(run(CFABRIC, conditional), code=5)
        expect(run(CFABRIC, "-D", "WITH_BRANCH", conditional), code=3)
        expect(run(*posix_cli, "-DWITH_BRANCH", conditional), code=7)
        expect(run(*posix_cli, "--link", "-DWITH_BRANCH", conditional), code=7)
        constants = fixture(directory, "constants.vala", CONSTANTS)
        constants_output = "board size=13 first=1 factor=5.0 match=1\n"
        expect(run(*posix_cli, numeric, "direct"), "49 32 3 4 direct\n")
        expect(run(*posix_cli, "--lang=vala", "-e", NUMERIC), "49 32 3 4 none\n")
        dynamic = fixture(directory, "dynamic.vala", DYNAMIC_ARRAYS)
        expect(run(*posix_cli, dynamic, "argument"), code=42)
        arrays = fixture(directory, "array_results.vala", ARRAY_RESULTS)
        expect(run(*posix_cli, arrays), code=42)
        append = fixture(directory, "array_append.vala", ARRAY_APPEND)
        expect(run(*posix_cli, append), code=42)
        slices = fixture(directory, "array_slice.vala", ARRAY_SLICES)
        expect(run(*posix_cli, slices), code=42)
        expect(run(*posix_cli, formatting), formatted_output)
        expect(run(*posix_cli, formatting, env={**os.environ, "CF_NO_OPT": "1"}), formatted_output)
        concat = fixture(directory, "concat.vala", CONCAT)
        expect(run(*posix_cli, concat), "leftright right\n")
        templates = fixture(directory, "templates.vala", TEMPLATES)
        multiline = fixture(directory, "multiline.vala", MULTILINE)
        expect(run(*posix_cli, multiline), code=42)
        static_members = fixture(directory, "static_members.vala", STATIC_MEMBERS)
        expect(run(*posix_cli, static_members), code=42)
        nested_types = fixture(directory, "nested_types.vala", NESTED_TYPES)
        expect(run(*posix_cli, nested_types), code=42)
        accessors = fixture(directory, "accessors.vala", ACCESSORS)
        expect(run(*posix_cli, accessors), code=42)
        expect(run(*posix_cli, accessors, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        unterminated = run(*posix_cli, "--lang=vala", "-e", 'void main () { print ("""unterminated\n')
        assert unterminated.returncode == 1 and "unterminated verbatim string" in unterminated.stderr
        expect(run(*posix_cli, templates), "Hi World 42 true 100%!\n")
        coalesce = fixture(directory, "coalesce.vala", COALESCE)
        expect(run(*posix_cli, coalesce), "made\npresent fallback\n")
        move = fixture(directory, "move.vala", OWNERSHIP_TRANSFER)
        expect(run(*posix_cli, move), "42 1 42 1\n")
        expect(run(*posix_cli, objects), "14 17 19 18\n")
        object_example = ROOT / "examples/vala/objects.vala"
        expect(run(*posix_cli, object_example), "original=8 copy=11 marker=13 moves=1\n")
        inline = fixture(directory, "inline.vala", INLINE_FUNCTIONS)
        expect(run(*posix_cli, inline), code=42)
        trace_env = {**os.environ, "CF_INLINE_DEBUG": "1"}
        hinted = run(*posix_cli, inline, env=trace_env)
        expect(hinted, code=42)
        assert any("main <- evaluate " in line and "-> YES" in line for line in hinted.stderr.splitlines())
        no_hint = run(*posix_cli, "--lang=vala", "-e", INLINE_FUNCTIONS.replace("inline int", "int"), env=trace_env)
        expect(no_hint, code=42)
        assert any("main <- evaluate " in line and "-> no" in line for line in no_hint.stderr.splitlines())
        inheritance = fixture(directory, "inheritance.vala", INHERITANCE)
        inheritance_output = "1 2 3 1 2 3 6 6 7 6 7 \n"
        expect(run(*posix_cli, inheritance), inheritance_output, code=42)
        expect(run(*posix_cli, inheritance, env={**os.environ, "CF_NO_OPT": "1"}), inheritance_output, code=42)
        virtual = fixture(directory, "virtual.vala", VIRTUAL_METHODS)
        expect(run(*posix_cli, virtual), code=42)
        expect(run(*posix_cli, virtual, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        interfaces = fixture(directory, "interfaces.vala", INTERFACES)
        expect(run(*posix_cli, interfaces), code=42)
        expect(run(*posix_cli, interfaces, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        casts = fixture(directory, "casts.vala", TYPE_CASTS)
        expect(run(*posix_cli, casts), "disposed\n", code=42)
        expect(run(*posix_cli, casts, env={**os.environ, "CF_NO_OPT": "1"}), "disposed\n", code=42)
        interface_properties = fixture(directory, "interface_properties.vala", INTERFACE_PROPERTIES)
        expect(run(*posix_cli, interface_properties), code=42)
        expect(run(*posix_cli, interface_properties, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        compact = fixture(directory, "compact.vala", COMPACT)
        expect(run(*posix_cli, compact), code=42)
        destructors = fixture(directory, "destructors.vala", DESTRUCTORS)
        expect(run(*posix_cli, destructors), "owner=7\nresource=7\n")
        properties = fixture(directory, "properties.vala", PROPERTIES)
        expect(run(*posix_cli, properties), code=42)
        delegates = fixture(directory, "delegates.vala", DELEGATES)
        expect(run(*posix_cli, delegates), code=42)
        closures = fixture(directory, "closures.vala", CLOSURES)
        expect(run(*posix_cli, closures), code=42)
        enums = fixture(directory, "enums.vala", ENUMS)
        expect(run(*posix_cli, enums), code=15)
        defaults = fixture(directory, "defaults.vala", DEFAULTS)
        expect(run(*posix_cli, defaults), code=42)
        switches = fixture(directory, "switches.vala", SWITCHES)
        expect(run(*posix_cli, switches), code=42)
        namespaces = fixture(directory, "namespaces.vala", NAMESPACES)
        expect(run(*posix_cli, namespaces), code=42)
        generics = fixture(directory, "generics.vala", GENERICS)
        expect(run(*posix_cli, generics), "42 hello\n")
        by_ref = fixture(directory, "by_ref.vala", BY_REFERENCE)
        expect(run(*posix_cli, by_ref), code=42)
        bindings = directory / "bindings"
        bindings.mkdir()
        fixture(bindings, "audit-vala.pc", "Name: Vala audit\nDescription: libc fixture\nVersion: 1.0\n")
        fixture(bindings, "audit-vala.vapi", "namespace Audit {}\n")
        fixture(bindings, "audit-vala.deps", "# Native declarations\naudit-libc\n")
        fixture(bindings, "audit-libc.vapi", '''
            [CCode (cheader_filename = "stdlib.h")]
            namespace Audit {
                [CCode (cname = "abs")]
                public int absolute (int value);
            }
        ''')
        vapi = fixture(directory, "vapi.vala", "using Audit; int main () { return Audit.absolute (-42); }")
        vapi_env = {**os.environ, "PKG_CONFIG_PATH": str(bindings)}
        expect(run(*posix_cli, "--pkg", "audit-vala", "--vapidir", bindings, vapi, env=vapi_env), code=42)
        expect(run(*posix_cli, closures, env={**os.environ, "CF_NO_OPT": "1"}), code=42)
        expect(run(*posix_cli, "--link", posix), "posix\n")
        expect(run(CFABRIC, "--pkg=posix", posix), "posix\n")
        expect(run(CFABRIC, "--pkg", "posix", "--link", posix), "posix\n")
        expect(run(*posix_cli, ROOT / "examples/vala/posix.vala"), "hello from POSIX\n")
        expect(run(CFABRIC, "--profile", "libc", "--lang=vala", "-e", r'''
            void main () { write (STDOUT_FILENO, "%s".printf ("borrowed\n"), 9); }
        '''), "borrowed\n")
        glib_without_pkg = run(*posix_cli, "--lang=vala", "-e", GLIB)
        assert glib_without_pkg.returncode == 1 and "unknown function" in glib_without_pkg.stderr
        alternate = fixture(directory, "posix.source", POSIX)
        expect(run(*posix_cli, "--link", "--lang=vala", alternate), "posix\n")
        expect(run(*posix_cli, constants, env={**os.environ, "CF_NO_OPT": "1"}), constants_output)
        example = ROOT / "examples/vala/constants.vala"
        constant_netlist = run(*posix_cli, "--netlist", example, env={**os.environ, "CF_NO_OPT": "1"})
        expect(constant_netlist, "3 x 4 = 12 cells\n")
        assert "MUL" not in constant_netlist.stderr and "stack=0B" in constant_netlist.stderr

        netlist = run(*posix_cli, "--netlist", optimized)
        expect(netlist, code=42)
        assert "CORE_CALL" not in netlist.stderr and "stack=0B" in netlist.stderr, netlist.stderr
        expect(run(*posix_cli, optimized, env={**os.environ, "CF_NO_OPT": "1"}), code=42)

        nullable = fixture(directory, "nullable.vala", """
            int twice (int*? p) {
                if (p == null) return 1;
                if (p == null) return 2;
                return *p;
            }
            int replaced (int*? p, int*? other) {
                if (p == null) return 1;
                p = other;
                if (p == null) return 2;
                return *p;
            }
            int main () {
                int value = 39;
                return twice (&value) + twice (null) + replaced (&value, null);
            }
        """)
        optimized_nulls = run(*posix_cli, "--netlist", nullable)
        expect(optimized_nulls, code=42)
        for name, count in (("twice", 1), ("replaced", 2)):
            body = optimized_nulls.stderr.split(f"=== IP Core: {name} (", 1)[1].split("=== IP Core:", 1)[0]
            assert sum(line.split()[1].startswith("BR") for line in body.splitlines()[1:]) == count, body
        expect(run(*posix_cli, nullable, env={**os.environ, "CF_NO_OPT": "1"}), code=42)

        contracts = fixture(directory, "contracts.vala", """
            int calls () {
                int count = 0;
                int failed = checked (0, ref count);
                int warned = checked (1, ref count);
                int passed = checked (2, ref count);
                return failed + warned + passed + count;
            }
            int checked (int n, ref int count)
                requires (n >= 0)
                requires (n > 0)
                ensures (result > 1)
                ensures (count > 0)
            {
                count++;
                if (n == 1) return n;
                return n + 38;
            }
            int main () { return calls (); }
        """)
        for options in ({}, {"CF_NO_OPT": "1"}):
            checked = run(*posix_cli, contracts, env={**os.environ, **options})
            expect(checked, code=43)
            assert "'checked' violates its precondition" in checked.stderr, checked.stderr
            assert checked.stderr.count("precondition failed: n > 0") == 1, checked.stderr
            assert checked.stderr.count("postcondition failed: result > 1") == 1, checked.stderr

        contract_results = fixture(directory, "contract_results.vala", """
            struct Pair {
                public int value;
                public int read () ensures (result == this.value) { return value; }
            }
            Pair pair (int n) ensures (result.value == n) {
                Pair p = Pair ();
                p.value = n;
                return p;
            }
            int[] array (int n) requires (n > 0) ensures (result.length == 1) {
                return { n };
            }
            void finish (ref int n) ensures (n == 42) { n += 2; }
            int main () {
                int[] empty = array (0);
                int[] numbers = array (40);
                int n = pair (numbers[0]).read ();
                finish (ref n);
                return n + empty.length;
            }
        """)
        result = run(*posix_cli, contract_results)
        expect(result, code=42)
        assert result.stderr.count("precondition failed: n > 0") == 1, result.stderr
        assert "postcondition failed" not in result.stderr, result.stderr

        contract_opt = fixture(directory, "contract_opt.vala", """
            int guarded (int*? p) requires (p != null) {
                if (p == null) return 7;
                return *p;
            }
            int constant_check () ensures (result == 42) { return 42; }
            int main () {
                int n = constant_check ();
                return guarded (&n) + guarded (null);
            }
        """)
        result = run(*posix_cli, "--netlist", contract_opt)
        expect(result, code=42)
        guarded = result.stderr.split("=== IP Core: guarded (", 1)[1].split("=== IP Core:", 1)[0]
        assert sum(line.split()[1].startswith("BR") for line in guarded.splitlines()[1:]) == 1, guarded
        proven = result.stderr.split("=== IP Core: constant_check (", 1)[1].split("=== IP Core:", 1)[0]
        assert "BR" not in proven and "EXTERN_CALL" not in proven, proven

        contract_ranges = fixture(directory, "contract_ranges.vala", """
            int effects;
            bool record (bool answer) { effects++; return answer; }
            int half (int n) requires (n >= 0) ensures (result >= 0) { return n / 2; }
            int narrow (int n) requires (n > 0) requires (n >= 0) ensures (result >= 0) { return n; }
            int bounded (int n) requires (n >= 0) requires (n < 99) ensures (result > 0) { return n + 1; }
            uint bounded_unsigned (uint n) requires (99U > n) ensures (result > 0U) { return n + 1U; }
            int identity (int n) ensures (result == n) { return n; }
            int branch (int n) ensures (result >= 0) { if (n >= 0) return n; return 0; }
            inline int checked_half (int n) requires (n >= 0) ensures (result >= 0) { return n / 2; }
            int proven_call (int n) { if (n >= 0) return checked_half (n); return checked_half (12); }
            int overflowing (int n) requires (n >= 0) ensures (result > 0) { return n + 1; }
            int changed (int n, bool reset)
                requires (n > 0)
                ensures (result > 0)
                ensures (result >= 0)
            {
                if (reset) n = -2;
                return n;
            }
            int observed (int n) requires (n > 0) ensures (record (result > 0)) { return n; }
            int main () {
                if (half (-1) != 0 || overflowing (int.MAX) != int.MIN || changed (1, true) != -2)
                    return 1;
                if (observed (1) != 1 || effects != 1 || bounded_unsigned (5U) != 6U || identity (9) != 9)
                    return 2;
                return narrow (10) + bounded (15) + branch (4) + proven_call (24);
            }
        """)
        for options in ({}, {"CF_NO_OPT": "1"}):
            checked = run(*posix_cli, contract_ranges, env={**os.environ, **options})
            expect(checked, code=42)
            for diagnostic in ("half: precondition failed: n >= 0",
                               "overflowing: postcondition failed: result > 0",
                               "changed: postcondition failed: result > 0",
                               "changed: postcondition failed: result >= 0"):
                assert checked.stderr.count(diagnostic) == 1, checked.stderr
        emitted = run(*posix_cli, "--netlist", contract_ranges)
        expect(emitted, code=42)
        for name, runtime_checks in (("half", 1), ("narrow", 1), ("bounded", 2), ("bounded_unsigned", 1),
                                     ("identity", 0), ("branch", 0), ("proven_call", 0)):
            core = emitted.stderr.split("=== IP Core: " + name + " (", 1)[1].split("=== IP Core:", 1)[0]
            assert core.count("extern=write") == runtime_checks, core

        wasm = directory / "program.wasm"
        expect(run(*posix_cli, "--wasm", "-o", wasm, optimized))
        if shutil.which("node"):
            js = (
                "const fs = require('fs');"
                "WebAssembly.instantiate(fs.readFileSync(process.argv[1])).then("
                "  ({instance}) => process.exit(Number(instance.exports.main())));"
            )
            expect(run("node", "-e", js, wasm), code=42)

        for source, diagnostic in (
            ('inline int main () { return 0; }', "main cannot be inline"),
            ('using Unknown; void main () {}', "unknown namespace"),
            ('class First : Second {} class Second : First {}', "recursive value type"),
            ('class Parent { private int n; } class Child : Parent { int read () { return n; } }',
             "inaccessible"),
            ('abstract class Shape { public abstract int area (); } class Square : Shape {}',
             "must implement"),
            ('class Shape { public override int area () { return 0; } }', "no virtual method"),
            ('abstract class Shape {} void main () { var value = new Shape (); }', "abstract class"),
            ('abstract class Shape { public Shape () {} }', "constructor of an abstract class"),
            ('sealed class FinalShape {} class Square : FinalShape {}', "cannot inherit a sealed class"),
            ('class Demo { public Demo () { this.other (); } public Demo.other () { this (); } }',
             "cyclic constructor chain"),
            ('class Demo { construct {} }', "construction block requires a GObject subclass"),
            ('class Demo { public void run () { int n = 0; lock (n) {} } }', "local variable cannot be locked"),
            ('struct Outer { class Inner {} }', "nested types require a class or interface"),
            ('class Outer { class Inner {} class Inner {} }', "duplicate type"),
            ('class Demo { public int value { get; private set; } } '
             'void main () { var d = new Demo (); d.value = 1; }', "setter is inaccessible"),
            ('class Demo { public int value { private get; set; } } '
             'int main () { var d = new Demo (); return d.value; }', "getter is inaccessible"),
            ('class Demo { public static int value { get; protected set; } } '
             'void main () { Demo.value++; }', "setter is inaccessible"),
            ('class Demo { public virtual int value { get; private set; } }', "cannot have a private accessor"),
            ('class Demo { public virtual int value { get; protected set; } } '
             'class Child : Demo { public override int value { get; public set; } } '
             'void main () { var c = new Child (); c.value = 1; }', "setter is inaccessible"),
            ('class Root {} interface Shape : Root { public abstract int area (); } class Square : Root, Shape {}',
             "must implement"),
            ('class Root {} interface Shape : Root {} class Square : Shape {}', "requires base class"),
            ('interface Shape : Square {} interface Square : Shape {}', "cyclic prerequisite"),
            ('void main () { var x = 1.5; int y = x; }', "requires a cast"),
            ('void main () { printf ("C only"); }', "unknown function"),
            ('void main () { const int N = 1; N++; }', "cannot assign to a constant"),
            ('void main () { int n = 1; const int N = n; }', "expected a constant expression"),
            ('int get () { return 1; } const int N = get ();', "expected a constant expression"),
            ('const int A = B; const int B = A;', "circular constant"),
            ('const int N = 1 / 0;', "division by zero in constant expression"),
            ('const uint8 N = 300;', "constant is out of range"),
            ('int read (int n) requires (n) { return n; }', "condition must be bool"),
            ('int read () ensures (n > 0) { int n = 1; return n; }', "unknown name 'n'"),
            ('void read () ensures (result > 0) {}', "unknown name 'result'"),
            ('#if GOBJECT\nvoid main () {}', "missing #endif"),
            ('#else\nvoid main () {}', "no matching #if"),
            ('void main () { switch (1) { case 1: break; case 1: break; } }', "duplicate switch case"),
            ('[Compact] class Counter { private int n; }', "private compact fields"),
            ('[Compact] class Counter {} void main () { var a = new Counter (); var b = a; }',
             "use unowned to borrow a compact class"),
        ):
            result = run(CFABRIC, "--lang=vala", "-e", source)
            assert result.returncode == 1 and diagnostic in result.stderr, result.stderr

        if hosted:
            exe = directory / "program"
            expect(run(*posix_cli, "-o", exe, contracts))
            compiled = run(exe)
            expect(compiled, code=43)
            assert compiled.stderr.count("precondition failed: n > 0") == 1, compiled.stderr
            assert compiled.stderr.count("postcondition failed: result > 1") == 1, compiled.stderr
            expect(run(*posix_cli, "-o", exe, formatting))
            expect(run(exe), formatted_output)
            expect(run(*posix_cli, "--exe", "-o", exe, constants))
            expect(run(exe), constants_output)
            expect(run(*posix_cli, "-o", exe, objects))
            expect(run(exe), "14 17 19 18\n")
            expect(run(*posix_cli, "-o", exe, inheritance))
            expect(run(exe), inheritance_output, code=42)
            expect(run(*posix_cli, "-o", exe, virtual))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, interfaces))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, casts))
            expect(run(exe), "disposed\n", code=42)
            expect(run(*posix_cli, "-o", exe, interface_properties))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, static_members))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, nested_types))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, accessors))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, compact))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, closures))
            expect(run(exe), code=42)
            expect(run(*posix_cli, "-o", exe, generics))
            expect(run(exe), "42 hello\n")
            expect(run(*posix_cli, "--pkg=audit-vala", f"--vapidir={bindings}", "-o", exe, vapi, env=vapi_env))
            expect(run(exe), code=42)
            c_source = fixture(directory, "bridge.c", C_INTEROP)
            c_object = directory / "bridge.o"
            vala = fixture(directory, "interop.vala", INTEROP)
            expect(run("cc", "-c", "-o", c_object, c_source))
            expect(run(*posix_cli, "-o", exe, vala, c_object))
            expect(run(exe), "14 21\n")
            abi = fixture(directory, "abi.vala", ABI_ATTRIBUTES)
            c_source_abi = fixture(directory, "abi.c", C_ABI_ATTRIBUTES)
            expect(run("cc", "-c", "-o", c_object, c_source_abi))
            expect(run(*posix_cli, "-o", exe, abi, c_object))
            expect(run(exe), code=104)
            # With both frontends enabled, the in-process linker can compile each TU.
            enabled = run(*posix_cli, "--lang=c", "--emit-only", "-e", "int main(void) { return 0; }")
            if enabled.returncode == 0:
                expect(run(*posix_cli, "--link", vala, c_source), "14 21\n")

        if shutil.which("pkg-config") and run("pkg-config", "--exists", "glib-2.0").returncode == 0:
            source = fixture(directory, "glib.vala", GLIB)
            libdir = Path(run("pkg-config", "--variable=libdir", "glib-2.0").stdout.strip())
            libname = "libglib-2.0.0.dylib" if sys.platform == "darwin" else "libglib-2.0.so.0"
            env = {**os.environ, "CFABRIC_GLIB": str(libdir / libname)}
            expect(run(CFABRIC, source, env=env), "ok:1\n")
            gtype = fixture(directory, "gtype.vala", GTYPE)
            expect(run(CFABRIC, gtype, env=env), "gchararray GObject 1\n")
            gobject = fixture(directory, "gobject.vala", GOBJECT_CLASSES)
            gobject_output = "DerivedCounter\nchild:12\nparent:live 42\n"
            checked = run(CFABRIC, contracts, env=env)
            expect(checked, code=42)
            assert "assertion 'n > 0' failed" in checked.stderr, checked.stderr
            assert "runtime check failed: (result > 1)" in checked.stderr, checked.stderr
            expect(run(CFABRIC, gobject, env=env), gobject_output, code=42)
            expect(run(CFABRIC, gobject, env={**env, "CF_NO_OPT": "1"}), gobject_output, code=42)
            ginterfaces = fixture(directory, "ginterfaces.vala", GOBJECT_INTERFACES)
            expect(run(CFABRIC, ginterfaces, env=env), code=42)
            expect(run(CFABRIC, ginterfaces, env={**env, "CF_NO_OPT": "1"}), code=42)
            reverse_interfaces = GOBJECT_INTERFACES.replace("NativeReadable, NativeReader",
                                                            "NativeReader, NativeReadable")
            expect(run(CFABRIC, "--lang=vala", "-e", reverse_interfaces, env=env), code=42)
            expect(run(CFABRIC, inheritance, env=env), inheritance_output, code=42)
            expect(run(CFABRIC, interfaces, env=env), code=42)
            expect(run(CFABRIC, casts, env=env), "disposed\n", code=42)
            expect(run(CFABRIC, interface_properties, env=env), code=42)
            expect(run(CFABRIC, static_members, env=env), code=42)
            expect(run(CFABRIC, nested_types, env=env), code=42)
            expect(run(CFABRIC, accessors, env=env), code=42)
            hashtable = fixture(directory, "hash.vala", GLIB_HASH)
            expect(run(CFABRIC, hashtable, env=env), "value=42 -17 1 0\n")
            sequences = fixture(directory, "sequences.vala", GLIB_SEQUENCES)
            expect(run(CFABRIC, sequences, env=env), "left right 5 1 queued\n")
            object_collections = fixture(directory, "object_collections.vala", GLIB_OBJECT_COLLECTIONS)
            generic_set = fixture(directory, "generic_set.vala", GLIB_GENERIC_SET)
            expect(run(CFABRIC, generic_set), code=42)
            if hosted:
                executable = directory / "generic_set"
                expect(run(CFABRIC, "--pkg", "gobject-2.0", "-o", executable, generic_set))
                expect(run(executable), code=42)
            compact_collections = fixture(directory, "compact_collections.vala", GLIB_COMPACT_COLLECTIONS)
            expect(run(CFABRIC, "--pkg", "glib-2.0", compact_collections), code=42)
            if hosted:
                executable = directory / "compact_collections"
                expect(run(CFABRIC, "--pkg", "glib-2.0", "-o", executable, compact_collections))
                expect(run(executable), code=42)
            expect(run(CFABRIC, object_collections, env=env), code=42)
            expect(run(*posix_cli, "--pkg", "glib-2.0", sequences, env=env), "left right 5 1 queued\n")
            expect(run(CFABRIC, "--profile=gobject", formatting, env=env), formatted_output)
            expect(run(CFABRIC, "--profile=gobject", concat, env=env), "leftright right\n")
            expect(run(CFABRIC, "--profile=gobject", templates, env=env), "Hi World 42 true 100%!\n")
            helpers = [fixture(directory, f"unit{i}.vala", f"int unit{i} () {{ return {i}; }}")
                       for i in range(3)]
            expect(run(CFABRIC, "--link", "--jobs=2", source, *helpers, env=env), "ok:1\n")
            if hosted:
                expect(run(CFABRIC, "-o", exe, gtype))
                expect(run(exe), "gchararray GObject 1\n")
                expect(run(CFABRIC, "-o", exe, gobject))
                expect(run(exe), gobject_output, code=42)
                expect(run(CFABRIC, "-o", exe, ginterfaces))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "-o", exe, interface_properties))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "-o", exe, static_members))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "-o", exe, nested_types))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "-o", exe, accessors))
                expect(run(exe), code=42)
                fundamental = fixture(directory, "fundamental.vala", FUNDAMENTAL_ABI)
                fundamental_bridge = fixture(directory, "fundamental.c", FUNDAMENTAL_BRIDGE)
                cflags = shlex.split(run("pkg-config", "--cflags", "gobject-2.0").stdout.strip())
                expect(run("cc", *cflags, "-c", "-o", c_object, fundamental_bridge))
                expect(run(CFABRIC, "--pkg", "gobject-2.0", "-o", exe, fundamental, c_object))
                expect(run(exe), "live", code=42)
                gobject_layout = fixture(directory, "gobject_layout.vala", GOBJECT_LAYOUT)
                gobject_bridge = fixture(directory, "gobject_layout.c", GOBJECT_LAYOUT_BRIDGE)
                expect(run("cc", *cflags, "-c", "-o", c_object, gobject_bridge))
                expect(run(CFABRIC, "--pkg", "gobject-2.0", "-o", exe, gobject_layout, c_object))
                expect(run(exe), code=42)
                gobject_members = fixture(directory, "gobject_members.vala", GOBJECT_MEMBERS)
                member_bridge = fixture(directory, "gobject_members.c", GOBJECT_MEMBERS_BRIDGE)
                expect(run("cc", *cflags, "-c", "-o", c_object, member_bridge))
                expect(run(CFABRIC, "--pkg", "gobject-2.0", "-o", exe, gobject_members, c_object))
                expect(run(exe), code=42)
                locks = fixture(directory, "locks.vala", LOCKS)
                lock_bridge = fixture(directory, "locks.c", LOCK_BRIDGE)
                expect(run("cc", "-pthread", "-c", "-o", c_object, lock_bridge))
                expect(run(CFABRIC, "--pkg", "gobject-2.0", "-o", exe, locks, c_object))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "-o", exe, hashtable))
                expect(run(exe), "value=42 -17 1 0\n")
                expect(run(CFABRIC, "-o", exe, sequences))
                expect(run(exe), "left right 5 1 queued\n")
                expect(run(CFABRIC, "-o", exe, object_collections))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "-o", exe, source))
                expect(run(exe), "ok:1\n")
                flags = shlex.split(run("pkg-config", "--libs", "glib-2.0").stdout)
                expect(run(CFABRIC, "-o", exe, *flags, source))
                expect(run(exe), "ok:1\n")
        else:
            print("  [SKIP] GLib development package unavailable")
        pkg_config = shutil.which("pkg-config")
        if pkg_config and run(pkg_config, "--exists", "gee-0.8").returncode == 0:
            gee = fixture(directory, "gee.vala", GEE_COLLECTIONS)
            expect(run(CFABRIC, "--pkg", "gee-0.8", gee), "one 42 1 1\n")
            gee_objects = fixture(directory, "gee_objects.vala", GEE_OBJECT_COLLECTIONS)
            expect(run(CFABRIC, "--pkg", "gee-0.8", gee_objects), code=42)
            if hosted:
                expect(run(CFABRIC, "--pkg", "gee-0.8", "-o", exe, gee))
                expect(run(exe), "one 42 1 1\n")
                expect(run(CFABRIC, "--pkg", "gee-0.8", "-o", exe, gee_objects))
                expect(run(exe), code=42)
        if pkg_config and run(pkg_config, "--exists", "gio-2.0").returncode == 0:
            construction = fixture(directory, "construction.vala", """
                class NamedApplication : GLib.Application {
                    public int count = 1;
                    public NamedApplication (string id) {
                        Object (application_id: id, flags: GLib.ApplicationFlags.DEFAULT_FLAGS);
                    }
                    construct {
                        if (g_application_get_application_id (this) == "org.cfabric.Construction") count++;
                    }
                }
                class TestApplication : NamedApplication {
                    public TestApplication () { base ("org.cfabric.Construction"); }
                    public TestApplication.named () { this (); }
                    construct { count *= 21; }
                }
                extern unowned string g_application_get_application_id (GLib.Application app);
                int main () {
                    var app = new TestApplication.named ();
                    return app is NamedApplication &&
                        g_application_get_application_id (app) == "org.cfabric.Construction" ? app.count : 1;
                }
            """)
            expect(run(CFABRIC, "--pkg", "gio-2.0", construction), code=42)
            foreign_cast = fixture(directory, "native_cast.vala", """
                int main () {
                    GLib.Object object = new GLib.Application ("org.cfabric.Cast", 0);
                    return object is GLib.Application && (object as GLib.Application) != null ? 42 : 1;
                }
            """)
            expect(run(CFABRIC, "--pkg", "gio-2.0", foreign_cast), code=42)
            gio = fixture(directory, "gio.vala", GIO_SIGNAL)
            shims = directory / "bin"
            shims.mkdir()
            for tool in ("pkg-config", "valac"):
                shim = fixture(shims, tool, "#!/bin/sh\nexit 99\n")
                shim.chmod(0o755)
            native_env = {**os.environ, "PATH": f"{shims}:{os.environ['PATH']}"}
            expect(run(CFABRIC, "--pkg", "gio-2.0", gio, env=native_env), "captured=42\n")
            if hosted:
                expect(run(CFABRIC, "--pkg", "gio-2.0", "-o", exe, construction))
                expect(run(exe), code=42)
                expect(run(CFABRIC, "--pkg=gio-2.0", "-o", exe, gio, env=native_env))
                expect(run(exe), "captured=42\n")
                if run(pkg_config, "--exists", "gtk4").returncode == 0:
                    gtk = ROOT / "examples/vala/gtkhello.vala"
                    expect(run(CFABRIC, "--pkg", "gtk4", "-o", exe, gtk, env=native_env))
                    help_text = run(exe, "--help")
                    assert help_text.returncode == 0 and "--help-gapplication" in help_text.stdout, help_text.stderr
    test_library()
    print("PASS: direct Vala frontend, struct methods, class lifetimes, and native ABI")


if __name__ == "__main__":
    main()
