# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 the Nakagawa Recomp authors

"""The Android app's added graphics driver (#6474, docs/ANDROID_GPU_DRIVER.md), without a device.

- The checks of a driver file, the saved choice and the way back after a failed start: the app's own
  GpuDrivers.java in a PC's Java, on ZIP files made here. No real driver is used.
- What GpuDriverStart.java does in a game's process and what the page (GpuDriverActivity.java) does, with
  stand-ins for the Android classes they call.
- The library that stands in for libvulkan.so, and the check that a driver lists a graphics device,
  compiled for this PC (Linux on x86-64) with stand-ins for Vulkan.

What needs Android itself (its linker, its libvulkan.so, a real driver) is in the page's device test.
"""

from __future__ import annotations

import itertools
import json
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from xml.etree import ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "android/app/src/main"
JAVA = MAIN / "java/io/github/jstar269/nakagawa"
CPP = MAIN / "cpp"
ANDROID_NS = "{http://schemas.android.com/apk/res/android}"

ANDROID_16 = 36
SMALL_PAGES, BIG_PAGES = 4096, 16384

_PROBE = """package io.github.jstar269.nakagawa;
import java.io.*;
/** One command a line, its fields split by tabs: command, folder, Android version, page size, and its own. */
class Probe {
    public static void main(String[] args) throws Exception {
        BufferedReader commands = new BufferedReader(new InputStreamReader(System.in, "UTF-8"));
        PrintStream out = new PrintStream(System.out, true, "UTF-8");
        for (String line; (line = commands.readLine()) != null; ) {
            String[] c = line.split("\\t", -1);
            GpuDrivers drivers = new GpuDrivers(new File(c[1]), Integer.parseInt(c[2]), Long.parseLong(c[3]));
            String answer = "ok";
            if (c[0].equals("steps")) {   // for the next command
                Steps.left = Integer.parseInt(c[4]);
                Steps.what = c[5];
                Steps.meanwhile = () -> {
                    try (InputStream in = new FileInputStream(c[6])) { drivers.add(in); }
                    return null;
                };
                out.println("ok");
                continue;
            }
            try {
                switch (c[0]) {
                    case "add": try (InputStream in = new FileInputStream(c[4])) { drivers.add(in); } break;
                    case "zeros": drivers.add(new InputStream() {
                        long left = Long.parseLong(c[4]);
                        public int read() { return left-- > 0 ? 0 : -1; }
                        public int read(byte[] to, int at, int size) {
                            int n = (int) Math.min(left, size);
                            left -= n;
                            return n == 0 ? -1 : n;
                        }
                    }); break;
                    case "choose": drivers.choose(c[4].equals("added")); break;
                    case "remove": drivers.remove(); break;
                    case "tidy": drivers.tidy(); break;
                    case "settle": answer = String.valueOf(drivers.settle()); break;
                    case "start": answer = String.valueOf(drivers.begin(GpuDrivers.authentic(
                            c[4].equals("-") ? null : c[4], c[5].equals("-") ? null : c[5]), driver -> {
                        if (!drivers.trying().exists()) throw new IllegalStateException("no mark");
                        if (c[6].equals("crash")) Runtime.getRuntime().halt(139);
                        if (!new File(driver.folder, driver.library).isFile()) return "no library";
                        return c[6].isEmpty() ? null : c[6];
                    })); break;
                    case "state": break;
                    default: throw new IllegalArgumentException(line);
                }
            } catch (GpuDrivers.RefusedException e) {
                answer = e.reason + ": " + e.getMessage();
            } catch (IOException | RuntimeException | Steps.Stop e) {
                answer = e.toString();
            }
            Steps.left = -1;
            Steps.stopped = false;
            GpuDrivers.Driver added = drivers.added();
            out.println(String.join("\\t", answer, added == null ? "-" : added.name,
                    drivers.chosen() ? "added" : "built-in", String.valueOf(drivers.failure()),
                    drivers.trying().exists() ? "trying" : "-"));
        }
    }
}
"""

_STEPS = """package io.github.jstar269.nakagawa;
import java.io.*;
import java.nio.file.*;
import java.util.concurrent.Callable;
/** GpuDrivers' changes to storage, counted, with something else at one of them (JavaTestCase.compile). */
class Steps {
    /** The app ends here: nothing that follows, in a finally either, changes storage. */
    static class Stop extends Error { }
    static int left = -1;
    static String what;
    static Callable<Void> meanwhile;
    static boolean stopped;
    static void step() throws IOException {
        if (stopped) throw new Stop();
        if (left < 0 || left-- > 0) return;
        if (what.equals("stop")) { stopped = true; throw new Stop(); }
        if (what.equals("full")) throw new IOException("No space left on device");
        try { meanwhile.call(); } catch (Exception e) { throw new AssertionError(e); }
    }
    static void writeText(File file, String text) throws IOException {
        try { step(); } catch (IOException e) { new FileOutputStream(file).close(); throw e; }   // full once it is there
        ToolchainArchive.writeText(file, text);
    }
    static String readText(File file) { return ToolchainArchive.readText(file); }
    static void deleteTree(File file) throws IOException {
        File[] children = file.listFiles();
        if (children != null) for (File child : children) deleteTree(child);
        if (file.exists()) { step(); ToolchainArchive.deleteTree(file); }
    }
    static void deleteIfExists(Path file) throws IOException { if (Files.exists(file)) { step(); Files.delete(file); } }
    static void createDirectory(Path folder) throws IOException { step(); Files.createDirectory(folder); }
    static void createDirectories(Path folder) throws IOException { step(); Files.createDirectories(folder); }
    static void move(Path from, Path to, CopyOption how) throws IOException { step(); Files.move(from, to, how); }
}
"""

# The Android classes GpuDriverStart.java and GpuDriverActivity.java call, and what they use of the app's own.
_ANDROID = {
    "android/app/Activity.java": """package android.app;
import android.content.Intent;
public class Activity extends android.content.Context {
    public static final int RESULT_OK = -1;
    /** What waits for the main thread. */
    public static final java.util.concurrent.BlockingQueue<Runnable> MAIN = new java.util.concurrent.LinkedBlockingQueue<>();
    public android.view.View root;
    public int asked;
    protected void onCreate(android.os.Bundle state) { }
    protected void onResume() { }
    protected void onDestroy() { }
    protected void onActivityResult(int request, int result, Intent data) { }
    public void setTitle(int text) { }
    public void setContentView(android.view.View view) { root = view; }
    public void startActivityForResult(Intent intent, int request) { asked = request; }
    public void runOnUiThread(Runnable what) { MAIN.add(what); }
}""",
    "android/app/ActivityManager.java": """package android.app;
public class ActivityManager {
    public static class RunningAppProcessInfo { public String processName; }
    public static String[] running = {"app"};
    public java.util.List<RunningAppProcessInfo> getRunningAppProcesses() {
        java.util.List<RunningAppProcessInfo> all = new java.util.ArrayList<>();
        for (String name : running) { all.add(new RunningAppProcessInfo()); all.get(all.size() - 1).processName = name; }
        return all;
    }
}""",
    "android/content/ActivityNotFoundException.java": """package android.content;
public class ActivityNotFoundException extends RuntimeException { }""",
    "android/content/ContentResolver.java": """package android.content;
public class ContentResolver {
    public java.io.InputStream openInputStream(android.net.Uri file) throws java.io.FileNotFoundException {
        return new java.io.FileInputStream(file.path);
    }
}""",
    "android/content/Context.java": """package android.content;
import io.github.jstar269.nakagawa.R;
public class Context {
    public java.io.File getFilesDir() { return new java.io.File(System.getenv("NK_TEST_FILES")); }
    public android.content.pm.ApplicationInfo getApplicationInfo() { return new android.content.pm.ApplicationInfo(); }
    public ContentResolver getContentResolver() { return new ContentResolver(); }
    public android.content.res.Resources getResources() { return new android.content.res.Resources(); }
    public String getString(int text, Object... values) { return String.format(R.TEXTS[text], values); }
    public <T> T getSystemService(Class<T> service) {
        try { return service.getConstructor().newInstance(); } catch (Exception e) { throw new AssertionError(e); }
    }
}""",
    "android/content/Intent.java": """package android.content;
public class Intent {
    public static final String ACTION_VIEW = "view", ACTION_OPEN_DOCUMENT = "open", CATEGORY_OPENABLE = "openable";
    android.net.Uri data;
    public Intent(String action) { }
    public Intent(Context context, Class<?> page) { }
    public Intent(android.net.Uri data) { this.data = data; }
    public Intent setAction(String action) { return this; }
    public Intent addCategory(String category) { return this; }
    public Intent setType(String type) { return this; }
    public android.net.Uri getData() { return data; }
}""",
    "android/content/pm/ApplicationInfo.java": """package android.content.pm;
public class ApplicationInfo { public String nativeLibraryDir = System.getenv("NK_TEST_FILES") + "/lib"; }""",
    "android/content/pm/ShortcutInfo.java": """package android.content.pm;
public class ShortcutInfo {
    public static class Builder {
        public Builder(android.content.Context context, String id) { }
        public Builder setShortLabel(String text) { return this; }
        public Builder setIcon(android.graphics.drawable.Icon icon) { return this; }
        public Builder setIntent(android.content.Intent intent) { return this; }
        public ShortcutInfo build() { return new ShortcutInfo(); }
    }
}""",
    "android/content/pm/ShortcutManager.java": """package android.content.pm;
public class ShortcutManager { public void pushDynamicShortcut(ShortcutInfo shortcut) { } }""",
    "android/content/res/Resources.java": """package android.content.res;
public class Resources {
    public static class DisplayMetrics { public float density = 1; }
    public DisplayMetrics getDisplayMetrics() { return new DisplayMetrics(); }
}""",
    "android/graphics/Insets.java": """package android.graphics;
public class Insets { public int left, top, right, bottom; }""",
    "android/graphics/drawable/Icon.java": """package android.graphics.drawable;
public class Icon { public static Icon createWithResource(android.content.Context context, int id) { return null; } }""",
    "android/net/Uri.java": """package android.net;
public class Uri { public final String path; public Uri(String path) { this.path = path; } }""",
    "android/os/Bundle.java": """package android.os;
public class Bundle { }""",
    "android/os/Build.java": """package android.os;
public class Build { public static class VERSION { public static int SDK_INT = 36; } }""",
    "android/system/Os.java": """package android.system;
public class Os {
    public static String getenv(String name) { return System.getenv(name); }
    public static long sysconf(int name) { return 4096; }
}""",
    "android/system/OsConstants.java": """package android.system;
public class OsConstants { public static int _SC_PAGESIZE = 1; }""",
    "android/util/Log.java": """package android.util;
public class Log {
    public static int i(String tag, String text) { System.out.println("log " + text); return 0; }
    public static int w(String tag, String text) { return i(tag, text); }
    public static int w(String tag, String text, Throwable why) { return i(tag, text); }
    public static int e(String tag, String text, Throwable why) { return i(tag, text); }
}""",
    "android/view/View.java": """package android.view;
public class View {
    public interface OnClickListener { void onClick(View view); }
    public interface OnApplyWindowInsetsListener { WindowInsets onApplyWindowInsets(View view, WindowInsets insets); }
    public static final int ACCESSIBILITY_LIVE_REGION_POLITE = 1;
    public final java.util.List<View> children = new java.util.ArrayList<>();
    public boolean enabled = true, filters;
    public int id;
    public OnClickListener click;
    public View(android.content.Context context) { }
    public void addView(View view) { children.add(view); }
    public void setId(int id) { this.id = id; }
    public void setEnabled(boolean enabled) { this.enabled = enabled; }
    public void setPadding(int left, int top, int right, int bottom) { }
    public void setAccessibilityLiveRegion(int mode) { }
    public void setFilterTouchesWhenObscured(boolean filters) { this.filters = filters; }
    public void setOnClickListener(OnClickListener click) { this.click = click; }
    public void setOnApplyWindowInsetsListener(OnApplyWindowInsetsListener listener) { }
    /** Every view from here down, this one first. */
    public java.util.stream.Stream<View> all() {
        return java.util.stream.Stream.concat(java.util.stream.Stream.of(this), children.stream().flatMap(View::all));
    }
}""",
    "android/view/WindowInsets.java": """package android.view;
public class WindowInsets {
    public static final WindowInsets CONSUMED = null;
    public static class Type {
        public static int systemBars() { return 1; }
        public static int displayCutout() { return 2; }
    }
    public android.graphics.Insets getInsets(int types) { return new android.graphics.Insets(); }
}""",
    "android/widget/TextView.java": """package android.widget;
public class TextView extends android.view.View {
    public String text = "";
    public TextView(android.content.Context context) { super(context); }
    public void setText(String text) { this.text = text; }
    public void setText(int text) { this.text = io.github.jstar269.nakagawa.R.TEXTS[text]; }
    public void setTextSize(float size) { }
}""",
    "android/widget/Button.java": """package android.widget;
public class Button extends TextView { public Button(android.content.Context context) { super(context); } }""",
    "android/widget/RadioButton.java": """package android.widget;
public class RadioButton extends Button {
    public boolean checked;
    public RadioButton(android.content.Context context) { super(context); }
}""",
    "android/widget/LinearLayout.java": """package android.widget;
public class LinearLayout extends android.view.View {
    public static final int VERTICAL = 1;
    public LinearLayout(android.content.Context context) { super(context); }
    public void setOrientation(int orientation) { }
}""",
    "android/widget/RadioGroup.java": """package android.widget;
public class RadioGroup extends LinearLayout {
    public RadioGroup(android.content.Context context) { super(context); }
    public void check(int id) { for (android.view.View view : children) ((RadioButton) view).checked = view.id == id; }
}""",
    "android/widget/ScrollView.java": """package android.widget;
public class ScrollView extends android.view.View {
    public ScrollView(android.content.Context context) { super(context); }
}""",
    "android/widget/Toast.java": """package android.widget;
public class Toast {
    public static final int LENGTH_LONG = 1;
    int text;
    public static Toast makeText(android.content.Context context, int text, int length) {
        Toast toast = new Toast();
        toast.text = text;
        return toast;
    }
    public void show() { System.out.println("toast " + io.github.jstar269.nakagawa.R.NAMES[text]); }
}""",
    "io/github/jstar269/nakagawa/App.java": """package io.github.jstar269.nakagawa;
class NakagawaHost { static final String TAG = "test"; }
class Game {
    public static void main(String[] args) throws Exception {
        boolean window = System.getenv("NK_TEST_NO_WINDOW") == null;
        GpuDriverStart.begin(new android.app.Activity(), window);
        for (String mark : args) new java.io.File(System.getenv("NK_TEST_FILES"), mark).createNewFile();
        GpuDriverStart.begin(new android.app.Activity(), window);   // Android starts it again in the same process
        System.out.println("game");
    }
}""",
    "io/github/jstar269/nakagawa/Page.java": """package io.github.jstar269.nakagawa;
import android.content.Intent;
import android.view.View;
import android.widget.*;
import java.util.stream.Collectors;
/** Runs the page: one action an argument, its fields split by |, and a line with what the page shows after each. */
class Page {
    public static void main(String[] args) throws Exception {
        System.setOut(new java.io.PrintStream(System.out, true, "UTF-8"));
        GpuDriverActivity page = null;
        for (String arg : args) {
            String[] c = arg.split("[|]");
            switch (c[0]) {
                case "game": android.app.ActivityManager.running = new String[] {"app", "app:title"}; break;
                case "open": page = new GpuDriverActivity(); page.onCreate(null); page.onResume(); break;
                case "close": page.onDestroy(); break;
                case "picked":   // request (0 for the one the page asked with), result, file
                    page.onActivityResult(c[1].equals("0") ? page.asked : Integer.parseInt(c[1]), Integer.parseInt(c[2]),
                            new Intent(new android.net.Uri(c[3])));
                    break;
                case "checked":   // and the page does not know yet
                    for (Thread thread : Thread.getAllStackTraces().keySet()) {
                        if (thread.getName().equals("gpu-driver")) thread.join();
                    }
                    break;
                case "main": android.app.Activity.MAIN.take().run(); break;   // once the file is checked
                case "press": case "covered":
                    View to = page.root.all().filter(view -> view instanceof TextView
                            && ((TextView) view).text.startsWith(c[1])).findFirst().get();
                    if (to.enabled && !(c[0].equals("covered") && page.root.filters)) to.click.onClick(to);
                    break;
                default: throw new IllegalArgumentException(arg);
            }
            if (page == null) continue;
            System.out.println(page.root.all().filter(view -> view instanceof RadioButton && ((RadioButton) view).checked)
                    .map(view -> ((TextView) view).text).collect(Collectors.joining(",")) + "|"
                    + page.root.all().filter(view -> view.enabled && view.click != null).count() + "|"
                    + ((TextView) page.root.children.get(0).children.get(4)).text);
        }
    }
}""",
}


def strings() -> dict[str, str]:
    """The app's sentences for an added driver, by their names."""
    return {node.get("name") or "": "".join(node.itertext()).replace("\\'", "'") for node in
            ET.parse(MAIN / "res/values/gpu_driver_strings.xml").getroot().iter("string")}


def resources() -> str:
    """R.java, with each text and its name."""
    texts = strings()
    return ("package io.github.jstar269.nakagawa;\npublic class R {\n    static class mipmap { static int ic_launcher; }\n"
            + "    public static class string { public static final int "
            + ", ".join(f"{name} = {at}" for at, name in enumerate(texts)) + "; }\n"
            + f"    public static final String[] NAMES = {{{', '.join(map(json.dumps, texts))}}};\n"
            + f"    public static final String[] TEXTS = {{{', '.join(map(json.dumps, texts.values()))}}};\n}}\n")


def library(*, machine: int = 183, bits: int = 2, kind: int = 3, align: int = BIG_PAGES, flags: int = 5,
            names: bytes = b"\0HMI\0", shift: int = 0, more: int = 0, dynamic: bool = True, size: int = 0) -> bytes:
    """The smallest shared library the checks take, for arm64 unless told otherwise."""
    strings, table = 0x200, 0x300
    entries = struct.pack("<6Q", 5, strings, 10, len(names), 0, 0)
    head = b"\x7fELF" + bytes([bits, 1, 1]) + bytes(9)
    head += struct.pack("<HHIQQQIHHHHHH", kind, machine, 1, 0, 64, 0, 0, 64, 56, 3, 0, 0, 0)
    head += struct.pack("<IIQQQQQQ", 1, flags, 0, 0, 0, table, table, align)
    head += struct.pack("<IIQQQQQQ", 1, 6, table, align + table + shift, align + table, len(entries) + more,
                        len(entries) + more, align)
    head += struct.pack("<IIQQQQQQ", 2 if dynamic else 4, 6, table, align + table, align + table, len(entries),
                        len(entries), 8)
    data = head.ljust(strings, b"\0") + names
    return (data.ljust(table, b"\0") + entries).ljust(size, b"\0")


def description(**changes: object) -> bytes:
    fields: dict[str, object] = {
        "schemaVersion": 1, "name": "Test driver", "description": "", "author": "", "packageVersion": "1",
        "vendor": "Mesa", "driverVersion": "1.2.3", "minApi": 27, "libraryName": "vulkan.test.so"}
    fields.update(changes)
    return json.dumps({name: value for name, value in fields.items() if value is not None}).encode()


def package(path: Path, *files: tuple[str, bytes], meta: bytes | None = None, main: bytes | None = None) -> Path:
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=1) as made:
        made.writestr("meta.json", description() if meta is None else meta)
        made.writestr("vulkan.test.so", library() if main is None else main)
        for name, data in files:
            made.writestr(zipfile.ZipInfo(name), data, zipfile.ZIP_DEFLATED)
    return path


def jdk_tool(name: str) -> str | None:
    home = os.environ.get("JAVA_HOME", "")
    return shutil.which(name) or (shutil.which(name, path=str(Path(home) / "bin")) if home else None)


class JavaTestCase(unittest.TestCase):
    classes: Path
    java: list[str]

    @classmethod
    def setUpClass(cls) -> None:
        javac, java = jdk_tool("javac"), jdk_tool("java")
        if not javac or not java:
            raise unittest.SkipTest("a JDK is required")
        folder = tempfile.TemporaryDirectory(prefix="nk-gpu-driver-")
        cls.addClassCleanup(folder.cleanup)
        source = Path(folder.name) / "source"
        cls.classes = Path(folder.name) / "classes"
        ours = {f"io/github/jstar269/nakagawa/{name}.java": (JAVA / f"{name}.java").read_text(encoding="utf-8")
                for name in ("GpuDrivers", "GpuDriverStart", "GpuDriverActivity", "ToolchainArchive")}
        cls.adapt(ours)
        sources = {**ours, **_ANDROID, "io/github/jstar269/nakagawa/Probe.java": _PROBE,
                   "io/github/jstar269/nakagawa/Steps.java": _STEPS, "io/github/jstar269/nakagawa/R.java": resources()}
        for name, text in sources.items():
            (source / name).parent.mkdir(parents=True, exist_ok=True)
            (source / name).write_text(text, encoding="utf-8")
        subprocess.run([javac, "-encoding", "UTF-8", "-d", str(cls.classes), *(str(source / name) for name in sources)],
                       check=True, timeout=90)
        # Newer Java for Windows deletes a read-only file only when told to; Android's always does.
        cls.java = [java, "-Djdk.io.File.allowDeleteReadOnlyFiles=true", "-cp", str(cls.classes)]

    @classmethod
    def adapt(cls, sources: dict[str, str]) -> None:
        """Changes the app's sources where a test needs to get in between."""

    @staticmethod
    def put(sources: dict[str, str], name: str, pattern: str, text: str, times: int) -> None:
        file = f"io/github/jstar269/nakagawa/{name}.java"
        sources[file], found = re.subn(pattern, text, sources[file])
        assert found >= times, f"{name}.java has {pattern} {found} times"

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="nk-gpu-driver-")
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)
        self.files = self.work / "files"
        self.zips = self.work / "zips"
        self.zips.mkdir()
        self.drivers = self.files / "gpu-driver"


class ProbeTestCase(JavaTestCase):
    """Asks GpuDrivers.java in one Java process."""

    def setUp(self) -> None:
        super().setUp()
        self.probe = subprocess.Popen([*self.java, "io.github.jstar269.nakagawa.Probe"], stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, text=True, encoding="utf-8")
        self.addCleanup(self._end)

    def _end(self) -> None:
        self.probe.communicate(timeout=30)

    def ask(self, command: str, *fields: str | Path, sdk: int = ANDROID_16, pages: int = SMALL_PAGES) -> list[str]:
        """The answer, the added driver's name, the choice, the last failure, and the mark of a start."""
        assert self.probe.stdin and self.probe.stdout
        self.probe.stdin.write("\t".join(map(str, (command, self.drivers, sdk, pages, *fields))) + "\n")
        self.probe.stdin.flush()
        return self.probe.stdout.readline().rstrip("\r\n").split("\t")

    def start(self, loaded: str = "", ace: str = "on", timing: str = "0") -> str:
        return self.ask("start", ace, timing, loaded)[0]

    def refused(self, file: Path, reason: str, **device: int) -> None:
        """The file is refused for this reason, and nothing of it is left."""
        answer = self.ask("add", file, **device)
        self.assertRegex(answer[0], f"^{reason}")
        self.assertEqual(answer[1:], ["-", "built-in", "null", "-"])
        self.assertEqual(list(self.files.rglob("*")), [self.drivers])
        self.assertEqual({path.name for path in self.work.iterdir()}, {"files", "zips"})

    def chosen(self) -> None:
        self.ask("add", package(self.zips / "good.zip"))
        self.assertEqual(self.ask("choose", "added"), ["ok", "Test driver (1.2.3)", "added", "null", "-"])


class DriverFileTests(ProbeTestCase):
    """GpuDrivers.java: what is added, what is refused, and what a start does."""

    def test_the_default_is_the_built_in_driver(self) -> None:
        self.assertEqual(self.ask("state"), ["ok", "-", "built-in", "null", "-"])
        self.assertEqual(self.start(), "BUILT_IN")
        self.assertFalse(self.drivers.exists(), "a start with the built-in driver writes nothing")
        # Adding a driver does not turn it on.
        self.assertEqual(self.ask("add", package(self.zips / "good.zip")),
                         ["ok", "Test driver (1.2.3)", "built-in", "null", "-"])
        self.assertEqual(self.start(), "BUILT_IN")

    def test_a_good_file_is_kept_whole_and_read_only(self) -> None:
        main, helper = library(), library(names=b"\0other\0")
        file = package(self.zips / "good.zip", ("libhelper.so", helper), ("README.txt", b"text"), ("docs/a.so", b"no"))
        self.assertEqual(self.ask("add", file, pages=BIG_PAGES)[0], "ok")
        kept = self.drivers / "driver"
        self.assertEqual(sorted(path.name for path in kept.iterdir()), ["libhelper.so", "record", "vulkan.test.so"])
        self.assertEqual((kept / "vulkan.test.so").read_bytes(), main)
        self.assertEqual((kept / "libhelper.so").read_bytes(), helper)
        for name in ("vulkan.test.so", "libhelper.so"):
            self.assertEqual((kept / name).stat().st_mode & 0o222, 0, "Android asks for read-only code")
        self.assertEqual([path.name for path in self.drivers.iterdir()], ["driver"])

    def test_descriptions(self) -> None:
        good = {
            "a byte-order mark": b"\xef\xbb\xbf" + description(),
            "other fields, nested": description(more={"a": [1, {"b": None}], "c": "\\\"\u00e9"}),
            "no driver version": description(driverVersion=None),
        }
        for case, meta in good.items():
            with self.subTest(case):
                self.assertEqual(self.ask("add", package(self.zips / "good.zip", meta=meta))[0], "ok")
        self.ask("add", package(self.zips / "good.zip", meta=description(name="A\n\u202edriver\u200b" + "x" * 200)))
        shown = self.ask("state")[1]
        self.assertEqual(shown, "Adriver" + "x" * 73 + " (1.2.3)")
        for version in (7, 7.5, True, {"major": 1}, [1], "", " \t", None):
            with self.subTest("no text as the driver version", version=version):
                meta = description(driverVersion=version)
                self.assertEqual(self.ask("add", package(self.zips / "good.zip", meta=meta))[:2], ["ok", "Test driver"])
        self.ask("remove")
        bad = {
            "not JSON": b"schemaVersion = 1", "empty": b"", "an array": b"[1]", "cut off": description()[:-1],
            "text after it": description() + b"{}", "a comma too many": description()[:-1] + b",}",
            "a name twice": description()[:-1] + b', "minApi": 1}',
            "another schema": description(schemaVersion=2), "no schema": description(schemaVersion=None),
            "no name": description(name=None), "a name that is a number": description(name=5),
            "an empty name": description(name=""), "a blank name": description(name=" \t "),
            "a name nobody can see": description(name="\u200b\u202e"),
            "no lowest Android": description(minApi=None), "no library": description(libraryName=None),
            "a library that is not there": description(libraryName="vulkan.other.so"),
            "a library outside": description(libraryName="../vulkan.test.so"),
            "a library by its path": description(libraryName="/system/lib64/libvulkan.so"),
            "nested without end": b'{"a":' * 30_000,
            "too long": description(description="x" * 70_000),
        }
        for case, meta in bad.items():
            with self.subTest(case):
                self.refused(package(self.zips / "bad.zip", meta=meta), "TOO_BIG" if case in (
                    "nested without end", "too long") else "NO_DESCRIPTION")
        with self.subTest("nested deeper than is read"):
            self.refused(package(self.zips / "bad.zip", meta=b'{"a":' * 9_000), "NO_DESCRIPTION")
        with zipfile.ZipFile(self.zips / "bad.zip", "w") as made:
            made.writestr("driver/meta.json", description())
            made.writestr("driver/vulkan.test.so", library())
        self.refused(self.zips / "bad.zip", "NO_DESCRIPTION: no meta.json")

    def test_a_driver_for_a_newer_android(self) -> None:
        file = package(self.zips / "new.zip", meta=description(minApi=34))
        self.refused(file, "NEWER_ANDROID", sdk=33)
        self.assertEqual(self.ask("add", file, sdk=34)[0], "ok")

    def test_libraries(self) -> None:
        cases = {
            "x86-64": ("OTHER_PROCESSOR", library(machine=62)),
            "32-bit ARM": ("OTHER_PROCESSOR", library(machine=40, bits=1)),
            "not a library": ("BAD_LIBRARY: not an ELF", b"#!/system/bin/sh\n" * 20),
            "empty": ("BAD_LIBRARY: a part is cut off", b""),
            "only a header": ("BAD_LIBRARY: a part is cut off", library()[:64]),
            "cut off": ("BAD_LIBRARY: a part is cut off", library()[:0x310]),
            "its data cut off": ("BAD_LIBRARY: a part is cut off", library(more=8)),
            "a program": ("BAD_LIBRARY: not a shared library", library(kind=2)),
            "nothing to load": ("BAD_LIBRARY: nothing to load", library(dynamic=False)),
            "code that can change": ("BAD_LIBRARY: code that can be written to", library(flags=7)),
            "out of place": ("BAD_LIBRARY: a part is out of place", library(shift=8)),
            "no driver": ("NOT_A_DRIVER", library(names=b"\0vkCreateInstance\0")),
        }
        for case, (reason, data) in cases.items():
            with self.subTest(case):
                self.refused(package(self.zips / "bad.zip", main=data), reason)
        with self.subTest("a second library"):
            self.refused(package(self.zips / "bad.zip", ("libhelper.so", library(machine=62))), "OTHER_PROCESSOR")
        with self.subTest("a name with a space"):
            self.refused(package(self.zips / "bad.zip", ("lib helper.so", library())), "BAD_LIBRARY")

    def test_a_library_for_smaller_pages(self) -> None:
        file = package(self.zips / "4k.zip", main=library(align=SMALL_PAGES))
        self.refused(file, "PAGE_SIZE", pages=BIG_PAGES)
        self.assertEqual(self.ask("add", file, pages=SMALL_PAGES)[0], "ok")

    def test_broken_files(self) -> None:
        good = package(self.zips / "good.zip").read_bytes()
        flipped = bytearray(good)
        # A byte of the library as it is stored, so that only its check sum can tell.
        with zipfile.ZipFile(self.zips / "stored.zip", "w") as made:
            made.writestr("meta.json", description())
            made.writestr("vulkan.test.so", library(size=0x1000))
        stored = bytearray((self.zips / "stored.zip").read_bytes())
        stored[stored.index(b"\x7fELF") + 0x900] ^= 1
        flipped[good.index(b"vulkan.test.so") + 30] ^= 0xFF
        cases = {"empty": b"", "not a ZIP": b"7z\xbc\xaf" * 64, "cut off": good[:-30], "start missing": good[40:],
                 "a changed byte": bytes(stored), "changed packed data": bytes(flipped)}
        for case, data in cases.items():
            with self.subTest(case):
                (self.zips / "bad.zip").write_bytes(data)
                self.refused(self.zips / "bad.zip", "BAD_ZIP")

    def test_hostile_names(self) -> None:
        for name in ("../outside.so", "a/../../outside.so", "/outside.so", "..\\outside.so", "C:outside.so", "..",
                     "a\nb.so"):
            with self.subTest(name):
                self.refused(package(self.zips / "bad.zip", (name, library())), "BAD_ZIP: a name leaves its folder")
        with self.subTest("the same name twice"):
            with self.assertWarns(UserWarning):
                file = package(self.zips / "bad.zip", ("vulkan.test.so", library(names=b"\0")))
            self.refused(file, "BAD_ZIP")

    def test_oversized_files(self) -> None:
        with self.subTest("the file itself"):
            self.assertRegex(self.ask("zeros", str((64 << 20) + 1))[0], "^TOO_BIG")
            self.assertEqual(list(self.drivers.iterdir()), [])
            self.assertRegex(self.ask("zeros", str(64 << 20))[0], "^BAD_ZIP")
        with self.subTest("too many files"):
            self.refused(package(self.zips / "bad.zip", *((f"{i}.txt", b"") for i in range(63))), "TOO_BIG")
            most = package(self.zips / "most.zip", *((f"{i}.txt", b"") for i in range(62)))
            self.assertEqual(self.ask("add", most)[0], "ok")
            self.ask("remove")
        with self.subTest("more unpacked than packed"):
            # Two good libraries of 130 MiB, mostly zeros: about 1 MB as a ZIP, over the limit together.
            big = library(size=130 << 20)
            file = package(self.zips / "bad.zip", ("libhelper.so", big), main=big)
            self.assertLess(file.stat().st_size, 4 << 20)
            self.refused(file, "TOO_BIG")

    def test_a_refused_file_leaves_the_driver_and_the_choice(self) -> None:
        self.chosen()
        before = (self.drivers / "driver/vulkan.test.so").read_bytes()
        answer = self.ask("add", package(self.zips / "bad.zip", main=library(machine=62)))
        self.assertEqual(answer, ["OTHER_PROCESSOR: machine 62", "Test driver (1.2.3)", "added", "null", "-"])
        self.assertEqual((self.drivers / "driver/vulkan.test.so").read_bytes(), before)

    def test_a_new_driver_is_the_players_to_choose(self) -> None:
        self.chosen()
        self.assertEqual(self.ask("add", package(self.zips / "next.zip", meta=description(name="Next"))),
                         ["ok", "Next (1.2.3)", "built-in", "null", "-"])

    def test_what_an_interrupted_add_left_is_gone_after_the_next(self) -> None:
        """Up to 320 MB. It goes with the next add, with Remove, and as the page opens."""
        good = package(self.zips / "good.zip")
        for command, *fields in (("add", good), ("remove",), ("tidy",)):
            with self.subTest(command):
                self.ask("add", good)
                for folder in ("incoming/driver", "previous"):
                    (self.drivers / folder).mkdir(parents=True)
                    (self.drivers / folder / "old.so").write_bytes(b"old")
                (self.drivers / "incoming/driver.zip").write_bytes(b"PK")
                self.assertEqual(self.ask(command, *fields)[0], "ok")
                self.assertEqual({path.relative_to(self.drivers).as_posix() for path in self.drivers.rglob("*")},
                                 set() if command == "remove" else {"driver", "driver/record", "driver/vulkan.test.so"})

    def test_remove(self) -> None:
        self.chosen()
        self.start()   # no pictures: the mark stays
        self.assertEqual(self.ask("state")[4], "trying")
        self.assertEqual(self.ask("remove"), ["ok", "-", "built-in", "null", "-"])
        self.assertEqual(list(self.drivers.iterdir()), [])

    def test_a_start_that_shows_pictures_stays_on_the_added_driver(self) -> None:
        self.chosen()
        for _ in range(2):
            self.assertEqual(self.start(), "ADDED")
            self.assertEqual(self.ask("state")[4], "trying")
            (self.drivers / "trying").unlink()   # what nk_gpu_vulkan.c does after the first pictures

    def test_a_start_that_fails_goes_back_at_once(self) -> None:
        self.chosen()
        self.assertEqual(self.start("no graphics device"), "FAILED")
        self.assertEqual(self.ask("state"), ["ok", "Test driver (1.2.3)", "built-in", "no graphics device", "-"])
        self.assertEqual(self.start(), "BUILT_IN", "said once, and the driver is not tried again by itself")
        # The player may try it again, and the old reason is gone.
        self.assertEqual(self.ask("choose", "added")[2:], ["added", "null", "-"])
        self.assertEqual(self.start(), "ADDED")

    def test_a_start_that_crashes_goes_back_the_next_time(self) -> None:
        self.chosen()
        crashed = subprocess.run([*self.java, "io.github.jstar269.nakagawa.Probe"], timeout=60, check=False, text=True,
                                 input=f"start\t{self.drivers}\t36\t4096\ton\t0\tcrash\n", capture_output=True)
        self.assertEqual((crashed.returncode, crashed.stdout), (139, ""))
        self.assertEqual(self.ask("state")[2:], ["added", "null", "trying"])
        self.assertEqual(self.start(), "STOPPED")
        self.assertEqual(self.ask("state")[2:], ["built-in", "", "-"])
        self.assertEqual(self.start(), "BUILT_IN")

    def test_a_crash_is_settled_whatever_comes_next(self) -> None:
        self.chosen()
        self.start()   # no pictures: the mark stays
        self.assertEqual(self.start(ace="off"), "STOPPED", "the next start plays in Authentic")
        self.ask("choose", "added")
        self.start()
        self.assertEqual(self.ask("settle"), ["true", "Test driver (1.2.3)", "built-in", "", "-"])
        self.assertEqual(self.ask("settle")[0], "false")

    def test_no_start_without_its_mark(self) -> None:
        self.chosen()
        (self.drivers / "trying").mkdir()   # a folder there: the mark cannot be written
        (self.drivers / "trying/in the way").write_bytes(b"")
        self.assertNotIn(self.start(), ("ADDED", "BUILT_IN"))
        self.assertEqual(self.ask("state")[2], "built-in")

    def test_authentic_always_uses_the_built_in_driver(self) -> None:
        self.chosen()
        for ace, timing in (("off", "0"), ("", "0"), ("-", "-"), ("off", "-")):
            with self.subTest(ace=ace, timing=timing):
                self.assertEqual(self.start(ace=ace, timing=timing), "BUILT_IN")
        self.assertEqual(self.ask("state")[2:], ["added", "null", "-"], "the choice waits for the other modes")
        for ace, timing in (("off", "1"), ("on", "0")):
            with self.subTest(ace=ace, timing=timing):
                self.assertEqual(self.start(ace=ace, timing=timing), "ADDED")
                (self.drivers / "trying").unlink()

    def test_a_damaged_folder_means_the_built_in_driver(self) -> None:
        for damage in ("driver/record", "driver/vulkan.test.so"):
            with self.subTest(damage):
                self.chosen()
                (self.drivers / damage).chmod(0o600)   # Windows deletes no read-only file
                (self.drivers / damage).unlink()
                self.assertEqual(self.ask("state")[2], "built-in")
                self.assertEqual(self.start(), "BUILT_IN")
        self.chosen()
        (self.drivers / "driver/record").write_bytes(b"library=../../x.so\nname=\x5cu12\n")   # cut-off escape
        self.assertEqual(self.start(), "BUILT_IN")


class StepTests(ProbeTestCase):
    """GpuDrivers.java with something in between its changes to storage (_STEPS)."""

    @classmethod
    def adapt(cls, sources: dict[str, str]) -> None:
        cls.put(sources, "GpuDrivers", r"\b(?:Files|ToolchainArchive)\.(?=\w+\()", "Steps.", 15)

    def test_an_add_stopped_anywhere_leaves_one_whole_driver(self) -> None:
        """The app can end at any change to storage. Then the page opens, or a game starts first."""
        names = {"Test driver (1.2.3)": {"record", "vulkan.test.so"},
                 "Next (1.2.3)": {"record", "vulkan.test.so", "libhelper.so"}}
        file = package(self.zips / "next.zip", ("libhelper.so", library(names=b"\0other\0")),
                       meta=description(name="Next"))
        for first in ("the page opens", "a game starts"):
            states, drivers = [], []
            for step in itertools.count():
                with self.subTest(first, step=step):
                    self.ask("remove")
                    self.chosen()
                    self.ask("steps", str(step), "stop", "")
                    answer = self.ask("add", file)
                    if answer[0] == "ok":
                        break
                    self.assertRegex(answer[0], "Steps.Stop$")
                    states.append({path.name for path in self.drivers.iterdir()})
                    if first == "a game starts":
                        chosen = (self.drivers / "use").exists()
                        self.assertEqual(self.start(), "ADDED" if chosen else "BUILT_IN")
                        if chosen:
                            self.assertEqual(self.ask("state")[1], "Test driver (1.2.3)")
                            (self.drivers / "trying").unlink()
                    _, name, choice, *_ = self.ask("tidy")
                    drivers.append(name)
                    self.assertEqual({path.name for path in (self.drivers / "driver").iterdir()}, names[name])
                    self.assertLessEqual({path.name for path in self.drivers.iterdir()}, {"driver", "use"})
                    self.assertFalse(name.startswith("Next") and choice == "added", "the player did not choose it")
            self.assertEqual(drivers, sorted(drivers, reverse=True), "the old driver up to one step, then the new one")
            self.assertEqual(set(drivers), set(names))
            for half in ({"incoming", "previous", "use"}, {"incoming", "previous"}, {"incoming", "previous", "driver"}):
                self.assertIn(half, states)

    def test_an_add_that_ends_while_a_game_starts(self) -> None:
        """The page and the game are two processes. The new driver is not chosen, so the game does not get it."""
        self.chosen()
        self.ask("steps", "0", "add", package(self.zips / "next.zip", meta=description(name="Next")))
        self.assertEqual(self.ask("start", "on", "0", ""), ["BUILT_IN", "Next (1.2.3)", "built-in", "null", "-"])

    def test_a_mark_that_finds_no_room(self) -> None:
        """The file is there before its storage is full. It is not the mark of a start that stopped."""
        self.chosen()
        self.ask("steps", "0", "full", "")
        self.assertEqual(self.ask("start", "on", "0", ""), [
            "java.io.IOException: No space left on device", "Test driver (1.2.3)", "added", "null", "-"])
        self.assertEqual(self.start(), "ADDED", "once there is room again")


class GameStartTests(JavaTestCase):
    """GpuDriverStart.java, once for each process of a game."""

    def game(self, *marks: str, **variables: str) -> list[str]:
        env = {name: value for name, value in os.environ.items() if not name.startswith("SR_")}
        ran = subprocess.run([*self.java, "io.github.jstar269.nakagawa.Game", *marks], check=True, timeout=60, text=True,
                             capture_output=True, env={**env, "NK_TEST_FILES": str(self.files), **variables})
        return ran.stdout.splitlines()

    def add(self) -> None:
        driver = self.drivers / "driver"
        driver.mkdir(parents=True, exist_ok=True)
        (driver / "vulkan.test.so").write_bytes(library())
        (driver / "record").write_text("library=vulkan.test.so\nname=Test driver\n", encoding="utf-8")
        (self.drivers / "use").touch()

    def test_the_default_start_does_nothing(self) -> None:
        self.assertEqual(self.game(SR_ACE="on"), ["game"])
        self.assertFalse(self.files.exists())

    def test_authentic_does_nothing_with_a_driver_chosen(self) -> None:
        self.add()
        self.assertEqual(self.game(SR_ACE="off", SR_EXPERIMENTAL_60HZ="0"), ["game"])

    def test_a_driver_that_does_not_load_is_said_once(self) -> None:
        """This PC has no libnk_gpu_driver.so, which is what a start with a missing library looks like."""
        self.add()
        said = self.game(SR_ACE="on")
        self.assertEqual(said[0], "log GPU_DRIVER_LOADING vulkan.test.so: Test driver")
        self.assertRegex(said[1], "^log GPU_DRIVER_FAILED: the game uses the built-in driver; .*nk_gpu_driver")
        self.assertEqual(said[2:], ["toast gpu_driver_toast_failed", "game"])
        self.assertEqual(self.game(SR_ACE="on"), ["game"])

    def test_a_crash_is_said_at_the_next_start(self) -> None:
        self.add()
        (self.drivers / "trying").touch()
        self.assertEqual(self.game(SR_ACE="off")[1:], ["toast gpu_driver_toast_stopped", "game"])
        self.assertEqual(self.game(SR_ACE="on"), ["game"])

    def test_a_run_without_a_window_says_nothing_about_a_driver(self) -> None:
        """--sched, which adb can ask a debug build for: no picture would ever delete the mark."""
        self.add()
        self.assertEqual(self.game(SR_ACE="on", NK_TEST_NO_WINDOW="1"), ["game"])
        self.assertEqual({path.name for path in self.drivers.iterdir()}, {"driver", "use"})

    def test_an_activity_that_starts_again_keeps_its_games_driver(self) -> None:
        """The marks of a start that worked and has shown no picture yet are not a crash in the same process."""
        self.add()
        (self.drivers / "use").unlink()
        self.assertEqual(self.game("gpu-driver/use", "gpu-driver/trying", SR_ACE="on"), ["game"])
        self.assertTrue((self.drivers / "use").exists() and (self.drivers / "trying").exists())

    def test_no_way_back_means_no_added_driver(self) -> None:
        self.add()
        (self.drivers / "trying/in the way").mkdir(parents=True)   # the mark cannot be written or deleted
        said = self.game(SR_ACE="on")
        self.assertRegex(said[0], "^log GPU_DRIVER_MARK_FAILED: the game uses the built-in driver")
        self.assertEqual(said[1:], ["toast gpu_driver_toast_storage", "game"], "the driver was never tried")


class PageTests(JavaTestCase):
    """GpuDriverActivity.java, on a device that can use an added driver."""

    @classmethod
    def adapt(cls, sources: dict[str, str]) -> None:
        cls.put(sources, "GpuDriverActivity", r'new File\("/dev/kgsl-3d0"\)',
                'new File(System.getenv("NK_TEST_FILES"), "kgsl")', 1)

    def setUp(self) -> None:
        super().setUp()
        self.strings = strings()
        (self.files / "lib").mkdir(parents=True)
        (self.files / "lib/libnk_gpu_driver.so").touch()
        (self.files / "kgsl").touch()
        self.zip = package(self.zips / "good.zip")

    def page(self, *actions: str) -> list[list[str]]:
        """After each action: the driver that is chosen, how many buttons can be pressed, and the sentence."""
        ran = subprocess.run([*self.java, "io.github.jstar269.nakagawa.Page", *actions], check=True, timeout=60,
                             encoding="utf-8", stdout=subprocess.PIPE, env={**os.environ, "NK_TEST_FILES": str(self.files)})
        return [line.split("|") for line in ran.stdout.splitlines() if not line.startswith("log ")]

    def test_a_file_is_added_chosen_and_removed(self) -> None:
        said = self.strings
        self.assertEqual(self.page("open", f"press|{said['gpu_driver_add']}", f"picked|0|-1|{self.zip}", "main",
                                   "press|Added", f"press|{said['gpu_driver_remove']}"), [
            ["Built-in", "2", ""], ["Built-in", "2", ""], ["Built-in", "0", said["gpu_driver_checking"]],
            ["Built-in", "4", said["gpu_driver_done"]], ["Added: Test driver (1.2.3)", "4", ""],
            ["Built-in", "2", said["gpu_driver_removed"]]])

    def test_only_the_file_the_page_asked_for_is_added(self) -> None:
        for answer in (f"picked|7|-1|{self.zip}", f"picked|1|0|{self.zip}", f"picked|1|1|{self.zip}"):
            with self.subTest(answer[:12]):
                self.assertEqual(self.page("open", answer)[1:], [["Built-in", "2", ""]])
        self.assertFalse(self.drivers.exists())

    def test_the_page_settles_a_start_that_stopped(self) -> None:
        self.page("open", f"picked|1|-1|{self.zip}", "main", "press|Added")
        (self.drivers / "trying").touch()
        self.assertEqual(self.page("game", "open"), [["Added: Test driver (1.2.3)", "4", ""]], "the game still starts")
        self.assertEqual(self.page("open"), [["Built-in", "4", self.strings["gpu_driver_stopped"]]])

    def test_the_page_clears_an_interrupted_add(self) -> None:
        for folder in ("incoming/driver", "previous"):
            (self.drivers / folder).mkdir(parents=True)
        self.page("open")
        self.assertEqual([path.name for path in self.drivers.iterdir()], ["driver"])

    def test_a_page_that_opens_while_a_file_is_checked_leaves_it_alone(self) -> None:
        """Android closes the page and opens it again. The file is still being added, and its end is said there."""
        said = self.strings
        checking = ["", "0", said["gpu_driver_checking"]]
        self.assertEqual(self.page("open", f"picked|1|-1|{self.zip}", "close", "open", "main")[3:],
                         [checking, ["Built-in", "4", said["gpu_driver_done"]]])

    def test_a_second_file_waits_its_turn(self) -> None:
        other = package(self.zips / "next.zip", meta=description(name="Next"))
        self.page("open", f"picked|1|-1|{self.zip}", "checked", f"picked|1|-1|{other}", "checked", "main")
        self.assertIn("name=Test driver", (self.drivers / "driver/record").read_text(encoding="utf-8"))

    def test_the_page_says_why_no_game_uses_the_driver(self) -> None:
        self.page("open", f"picked|1|-1|{self.zip}", "main", "press|Added")
        (self.drivers / "check/in the way").mkdir(parents=True)   # as with full storage, no mark can be written
        self.assertEqual(self.page("open"), [["Added: Test driver (1.2.3)", "4", self.strings["gpu_driver_no_mark"]]])

    def test_a_covered_page_takes_no_press(self) -> None:
        self.page("open", f"picked|1|-1|{self.zip}", "main")
        self.assertEqual([shown[0] for shown in self.page("open", "covered|Added", "press|Added")],
                         ["Built-in", "Built-in", "Added: Test driver (1.2.3)"])


# What nk_gpu_vulkan.c, nk_gpu_driver.cpp and the files below use of <vulkan/vulkan.h>, as Khronos has it
# (Vulkan-Headers, vulkan_core.h), so that each PC tests the same and none needs the headers.
_VULKAN_H = """#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define VKAPI_ATTR
#define VKAPI_CALL
#define VKAPI_PTR
#ifdef __cplusplus
#define VK_NULL_HANDLE nullptr
#else
#define VK_NULL_HANDLE ((void *)0)
#endif
#define VK_MAKE_API_VERSION(variant, major, minor, patch) \\
    ((((uint32_t)(variant)) << 29U) | (((uint32_t)(major)) << 22U) | (((uint32_t)(minor)) << 12U) | ((uint32_t)(patch)))
#define VK_API_VERSION_1_0 VK_MAKE_API_VERSION(0, 1, 0, 0)
#define VK_API_VERSION_1_1 VK_MAKE_API_VERSION(0, 1, 1, 0)
#define VK_API_VERSION_1_3 VK_MAKE_API_VERSION(0, 1, 3, 0)
#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256U
typedef uint32_t VkFlags, VkPipelineStageFlags, VkDependencyFlags;
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkAllocationCallbacks VkAllocationCallbacks;
typedef struct VkPresentInfoKHR VkPresentInfoKHR;
typedef struct VkMemoryBarrier VkMemoryBarrier;
typedef struct VkBufferMemoryBarrier VkBufferMemoryBarrier;
typedef struct VkImageMemoryBarrier VkImageMemoryBarrier;
typedef enum VkResult {
    VK_SUCCESS = 0, VK_INCOMPLETE = 5, VK_ERROR_DEVICE_LOST = -4, VK_ERROR_INCOMPATIBLE_DRIVER = -9,
    VK_SUBOPTIMAL_KHR = 1000001003, VK_RESULT_MAX_ENUM = 0x7FFFFFFF
} VkResult;
typedef enum VkStructureType {
    VK_STRUCTURE_TYPE_APPLICATION_INFO = 0, VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
    VK_STRUCTURE_TYPE_MAX_ENUM = 0x7FFFFFFF
} VkStructureType;
typedef struct VkApplicationInfo {
    VkStructureType sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;
typedef struct VkInstanceCreateInfo {
    VkStructureType sType;
    const void *pNext;
    VkFlags flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;
typedef struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;   /* an enum */
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint8_t pipelineCacheUUID[16];
    uint64_t limits[63];   /* two structures that nothing here reads, in their sizes */
    uint32_t sparseProperties[5];
} VkPhysicalDeviceProperties;
#define NK_VULKAN(result, name, ...) \\
    typedef result (VKAPI_PTR *PFN_##name)(__VA_ARGS__); \\
    VKAPI_ATTR result VKAPI_CALL name(__VA_ARGS__);
NK_VULKAN(VkResult, vkCreateInstance, const VkInstanceCreateInfo *, const VkAllocationCallbacks *, VkInstance *)
NK_VULKAN(void, vkDestroyInstance, VkInstance, const VkAllocationCallbacks *)
NK_VULKAN(VkResult, vkEnumeratePhysicalDevices, VkInstance, uint32_t *, VkPhysicalDevice *)
NK_VULKAN(void, vkGetPhysicalDeviceProperties, VkPhysicalDevice, VkPhysicalDeviceProperties *)
NK_VULKAN(void, vkCmdPipelineBarrier, VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
          uint32_t, const VkMemoryBarrier *, uint32_t, const VkBufferMemoryBarrier *, uint32_t,
          const VkImageMemoryBarrier *)
NK_VULKAN(VkResult, vkQueuePresentKHR, VkQueue, const VkPresentInfoKHR *)
#undef NK_VULKAN
#ifdef __cplusplus
}
#endif
"""


@unittest.skipUnless(sys.platform.startswith("linux") and platform.machine() == "x86_64" and shutil.which("c++"),
                     "needs a Linux C++ compiler on x86-64")
class NativeTests(unittest.TestCase):
    """nk_gpu_vulkan.c and nk_gpu_driver.cpp with stand-ins for Vulkan. This PC's linker, like Android's,
    gives a library that needs libvulkan.so the one with that DT_SONAME that is there first."""

    work: Path

    @classmethod
    def setUpClass(cls) -> None:
        folder = tempfile.TemporaryDirectory(prefix="nk-gpu-driver-")
        cls.addClassCleanup(folder.cleanup)
        cls.work = Path(folder.name)
        (cls.work / "vulkan").mkdir()
        (cls.work / "vulkan/vulkan.h").write_text(_VULKAN_H, encoding="utf-8")
        (cls.work / "nk_gpu_vulkan_functions.h").write_text("".join(
            f"NK_VULKAN_FUNCTION({name})\n" for name in (
                "vkCreateInstance", "vkDestroyInstance", "vkEnumeratePhysicalDevices",
                "vkGetPhysicalDeviceProperties", "vkCmdPipelineBarrier")), encoding="utf-8")
        vulkan = """#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>
VkResult vkCreateInstance(const VkInstanceCreateInfo *i, const VkAllocationCallbacks *a, VkInstance *o) {
    (void)i; (void)a; *o = (VkInstance)8; return RESULT; }
void vkDestroyInstance(VkInstance i, const VkAllocationCallbacks *a) { (void)i; (void)a; }
VkResult vkEnumeratePhysicalDevices(VkInstance i, uint32_t *n, VkPhysicalDevice *d) {
    (void)i; *n = DEVICES; if (DEVICES) *d = (VkPhysicalDevice)8; return VK_SUCCESS; }
void vkGetPhysicalDeviceProperties(VkPhysicalDevice d, VkPhysicalDeviceProperties *p) {
    (void)d; p->apiVersion = VERSION; strcpy(p->deviceName, NAME); }
void vkCmdPipelineBarrier(VkCommandBuffer b, VkPipelineStageFlags f, VkPipelineStageFlags t, VkDependencyFlags d,
        uint32_t m, const VkMemoryBarrier *ma, uint32_t n, const VkBufferMemoryBarrier *na, uint32_t i,
        const VkImageMemoryBarrier *ia) {
    printf("%s barrier %d %u %u %u %u %d %u %d %u %d\\n", NAME, (int)(long)b, f, t, d, m, (int)(long)ma, n,
           (int)(long)na, i, (int)(long)ia); }
#ifndef NO_PRESENT
VkResult vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *i) { (void)q; return (VkResult)(long)i; }
#endif
"""
        (cls.work / "vulkan.c").write_text(vulkan, encoding="utf-8")
        (cls.work / "game.c").write_text("""#include <vulkan/vulkan.h>
void play(int pictures, int result) {
    vkCmdPipelineBarrier((VkCommandBuffer)1, 2, 3, 4, 5, (void *)6, 7, (void *)8, 9, (void *)10);
    while (pictures--) if (vkQueuePresentKHR(0, (const void *)(long)result) != result) __builtin_trap();
}
""", encoding="utf-8")
        (cls.work / "process.c").write_text("""#include <dlfcn.h>
#include <stdlib.h>
int main(int argc, char **argv) {   /* process <pictures> <result> [<driver's library> <mark>] */
    if (argc > 3) {
        void *stand_in = dlopen("./libnk_gpu_vulkan.so", RTLD_NOW);
        void *vulkan = dlopen(argv[3], RTLD_NOW);
        void (*bind)(void *, const char *) = dlsym(stand_in, "nk_gpu_vulkan_bind");
        bind(vulkan, argv[4]);
    }
    void (*play)(int, int) = dlsym(dlopen("./libgame.so", RTLD_NOW), "play");
    play(atoi(argv[1]), atoi(argv[2]));
    return 0;
}
""", encoding="utf-8")
        (cls.work / "open.cpp").write_text("""#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include "driver.h"
#include "nk_gpu_driver.h"
void *adrenotools_open_libvulkan(int flags, HookImplParams *params) {   // the part that needs Android
    if (strcmp(params->customDriverName, "missing.so") == 0) { strcpy(params->error, "not there"); return nullptr; }
    void *vulkan = dlopen(params->hookLibDir, flags);
    if (strcmp(params->customDriverName, "unasked.so") != 0) params->driver = vulkan;
    return vulkan;
}
int main(int, char **argv) {
    char text[64];
    bool open = nk_gpu_driver_open(argv[1], "/", argv[2], text, sizeof(text)) != nullptr;
    printf("%s: %s\\n", open ? "open" : "no", text);
}
""", encoding="utf-8")
        strict = ["-Wall", "-Wextra", "-Werror", f"-I{cls.work}", f"-I{CPP}", f"-I{ROOT / 'third_party/adrenotools'}"]
        shared = ["-shared", "-fPIC", "-fvisibility=default", "-I."]
        for name, soname, macros in (
                ("libvulkan.so", "libvulkan.so", {"NAME": '"built-in"'}), ("added.so", "added.so", {"NAME": '"added"'}),
                ("empty.so", "empty.so", {"DEVICES": "0"}), ("old.so", "old.so", {"VERSION": "VK_API_VERSION_1_0"}),
                ("refuses.so", "refuses.so", {"RESULT": "VK_ERROR_INCOMPATIBLE_DRIVER"}),
                ("partial.so", "partial.so", {"NO_PRESENT": "1"})):
            values = {"NAME": '"test"', "DEVICES": "1", "VERSION": "VK_API_VERSION_1_3", "RESULT": "VK_SUCCESS",
                      **macros}
            cls.build("cc", *shared, *(f"-D{key}={value}" for key, value in values.items()), "vulkan.c", "-o", name,
                      f"-Wl,-soname,{soname}")
        cls.build("cc", *shared, *strict, "-fvisibility=hidden", "-DNK_GPU_VULKAN_HOST_TEST",
                  str(CPP / "nk_gpu_vulkan.c"), "-o", "libnk_gpu_vulkan.so", "-Wl,-soname,libvulkan.so")
        cls.build("cc", *shared, "game.c", "-o", "libgame.so", "-L.", "-Wl,--no-as-needed", "-lvulkan")
        cls.build("cc", "process.c", "-o", "process")
        # jni.h names only the types of the one function Java calls, which this program does not use.
        (cls.work / "jni.h").write_text("""#pragma once
#include <stdint.h>
#define JNIEXPORT
#define JNICALL
typedef int32_t jsize; typedef int64_t jlong; typedef void *jstring, *jobjectArray, *jclass;
struct JNIEnv {
    jsize GetStringLength(jstring); jsize GetStringUTFLength(jstring);
    void GetStringUTFRegion(jstring, jsize, jsize, char *);
    jstring NewStringUTF(const char *); void SetObjectArrayElement(jobjectArray, jsize, jstring); bool ExceptionCheck();
};
""", encoding="utf-8")
        cls.build("c++", "-std=c++20", "-O1", "-ffunction-sections", "-Wl,--gc-sections", *strict,
                  str(CPP / "nk_gpu_driver.cpp"), "open.cpp", "-o", "open")

    @classmethod
    def build(cls, *command: str) -> None:
        subprocess.run(command, cwd=cls.work, check=True, timeout=120)

    def run_game(self, pictures: int, result: int = 0, *added: str) -> tuple[str, str]:
        ran = subprocess.run(["./process", str(pictures), str(result), *added], cwd=self.work, check=True, timeout=60,
                             capture_output=True, text=True, env={**os.environ, "LD_LIBRARY_PATH": str(self.work)})
        return ran.stdout.strip(), ran.stderr.strip()

    def test_the_game_gets_the_built_in_library_without_the_stand_in(self) -> None:
        self.assertEqual(self.run_game(1)[0], "built-in barrier 1 2 3 4 5 6 7 8 9 10")

    def test_the_game_gets_the_added_driver_through_the_stand_in(self) -> None:
        """Ten arguments, four of them on the stack here: the jump leaves them as they are."""
        self.assertEqual(self.run_game(1, 0, "./added.so", "mark")[0], "added barrier 1 2 3 4 5 6 7 8 9 10")

    def test_the_mark_goes_after_sixty_pictures(self) -> None:
        header = (CPP / "nk_gpu_driver.h").read_text(encoding="utf-8")
        self.assertIn("#define NK_GPU_DRIVER_PICTURES 60\n", header)
        suboptimal, device_lost = 1000001003, -4
        for pictures, result, left in ((59, 0, True), (60, 0, False), (200, 0, False), (60, suboptimal, False),
                                       (200, device_lost, True)):
            with self.subTest(pictures=pictures, result=result):
                mark = self.work / "mark"
                mark.touch()
                said = self.run_game(pictures, result, "./added.so", "mark")[1]
                self.assertEqual((mark.exists(), said), (left, "" if left else "GPU_DRIVER_STARTED pictures=60"))

    def test_a_driver_has_to_list_a_device(self) -> None:
        for vulkan, driver, answer in (
                ("./added.so", "good.so", "open: added"),
                ("./empty.so", "good.so", "no: the driver lists no graphics device (0)"),
                ("./old.so", "good.so", "no: test has no Vulkan 1.1"),
                ("./refuses.so", "good.so", "no: vkCreateInstance answered -9"),
                ("./partial.so", "good.so", "no: this Android's libvulkan.so has no vkQueuePresentKHR"),
                ("./added.so", "unasked.so", "no: Android did not ask for a driver"),
                ("./added.so", "missing.so", "no: not there"),
                ("./" + "a" * 1100, "good.so", "no: a path is too long")):
            with self.subTest(vulkan=vulkan[:20], driver=driver):
                ran = subprocess.run(["./open", vulkan, driver], cwd=self.work, check=True, timeout=60,
                                     capture_output=True, text=True)
                self.assertEqual(ran.stdout.strip(), answer)


class AppContractTests(unittest.TestCase):
    """What the parts of the app say of each other."""

    def setUp(self) -> None:
        self.strings = strings()
        self.page = (JAVA / "GpuDriverActivity.java").read_text(encoding="utf-8")
        self.start = (JAVA / "GpuDriverStart.java").read_text(encoding="utf-8")

    def test_every_refusal_has_its_own_sentence(self) -> None:
        source = (JAVA / "GpuDrivers.java").read_text(encoding="utf-8")
        listed = re.search(r"enum Refusal \{([^}]*)\}", source)
        assert listed is not None
        reasons = {name.strip() for name in listed.group(1).split(",")}
        cases = dict(re.findall(r"case ([A-Z_]+): return R\.string\.(\w+);", self.page))
        self.assertEqual(reasons - set(cases), {"BAD_ZIP"}, "BAD_ZIP is the default")
        self.assertEqual(len(set(cases.values())), len(cases))
        for reason in reasons:
            self.assertIn(f"Refusal.{reason}", source)
        self.assertEqual(set(re.findall(r"R\.string\.(gpu_driver_\w+)", self.page + self.start)), set(self.strings))

    def test_the_page_says_what_a_driver_is(self) -> None:
        warning = self.strings["gpu_driver_warning"]
        for fact in ("is program code", "runs inside Nakagawa", "your games and saves", "downloads none"):
            self.assertIn(fact, warning)
        self.assertIn("R.string.gpu_driver_warning", self.page)
        self.assertIn("Authentic always use the built-in driver", self.strings["gpu_driver_about"])

    def test_a_game_looks_for_the_driver_before_its_libraries(self) -> None:
        title = (JAVA / "TitleActivity.java").read_text(encoding="utf-8")
        create = title[title.index("void onCreate("):title.index("private static boolean takeStickLock")]
        begin = create.index('GpuDriverStart.begin(this, Arrays.asList(mArgs).contains("--gui"));')
        self.assertLess(create.index("NakagawaHost.setenv(name, value);"), begin)
        self.assertLess(create.index("takeStickLock(getIntent())"), begin)
        self.assertLess(begin, create.index("super.onCreate(savedInstanceState);"))
        self.assertEqual(title.count("GpuDriverStart"), 1)

    def test_the_mark_is_deleted_only_by_the_library_the_start_binds(self) -> None:
        self.assertLess(self.start.index('System.loadLibrary("nk_gpu_driver")'),
                        self.start.index('System.loadLibrary("nk_gpu_vulkan")'))
        for name, file in (("open", "nk_gpu_driver.cpp"), ("bind", "nk_gpu_vulkan.c")):
            self.assertRegex(self.start, rf"private static native \w+ {name}\(")
            self.assertIn(f"Java_io_github_jstar269_nakagawa_GpuDriverStart_{name}(",
                          (CPP / file).read_text(encoding="utf-8"))

    def test_the_linker_was_read_where_the_page_says(self) -> None:
        for file in (ROOT / "docs/ANDROID_GPU_DRIVER.md", CPP / "nk_gpu_vulkan.c"):
            self.assertIn("Android 10, 11 and 14 to 17", file.read_text(encoding="utf-8"), file.name)

    def test_only_the_stand_in_says_it_is_libvulkan(self) -> None:
        """Under the file name libvulkan.so, Android's linker would take it for every game."""
        build = (ROOT / "android/app/gpu_driver.cmake").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^target_link_options\((\w+) PRIVATE -Wl,-soname,(\S+)\)", build, re.M),
                         [("nk_gpu_vulkan", "libvulkan.so")])
        self.assertNotIn("OUTPUT_NAME", build)
        wiring = (ROOT / "android/app/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(wiring, r'if\(CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a"\)\s*'
                                 r'include\([^)]*gpu_driver\.cmake"\)')
        # The hooks are opened by folder, so Android has to unpack the app's libraries into one.
        self.assertRegex((ROOT / "android/app/build.gradle.kts").read_text(encoding="utf-8"),
                         r"(?m)^\s*useLegacyPackaging = true$")

    def test_no_page_is_both_writable_and_code(self) -> None:
        """A game that plays with an added driver keeps what Android gives every app: no such page."""
        for source in (*sorted((ROOT / "third_party/adrenotools").rglob("*.c*")), *sorted(CPP.glob("nk_gpu_*"))):
            self.assertNotIn("PROT_WRITE | PROT_READ | PROT_EXEC", source.read_text(encoding="utf-8"), source.name)
        linker = (ROOT / "third_party/adrenotools/linkernsbypass/android_linker_ns.cpp").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"^\s*mprotect\(.*, (PROT_.*)\);", linker, re.M), ["PROT_READ | PROT_EXEC"] * 2)

    def test_the_page_runs_apart_from_games_and_takes_nothing_from_its_start(self) -> None:
        root = ET.parse(MAIN / "AndroidManifest.xml").getroot()
        page = next(node for node in root.iter("activity") if node.get(ANDROID_NS + "name") == ".GpuDriverActivity")
        self.assertIsNone(page.get(ANDROID_NS + "process"))
        # Any app can open it, and only as Android's settings do: with no file and no link.
        self.assertEqual([[(part.tag, dict(part.attrib)) for part in inner] for inner in page], [[
            ("action", {ANDROID_NS + "name": "android.intent.action.APPLICATION_PREFERENCES"}),
            ("category", {ANDROID_NS + "name": "android.intent.category.DEFAULT"})]])
        self.assertEqual([inner.tag for inner in page], ["intent-filter"])
        self.assertNotIn("getIntent", self.page)
        self.assertNotIn("onNewIntent", self.page)

    def test_no_driver_and_no_download(self) -> None:
        for name in ("GpuDrivers", "GpuDriverStart", "GpuDriverActivity"):
            self.assertNotRegex((JAVA / f"{name}.java").read_text(encoding="utf-8"), r"java\.net|HttpsGet|https?://")
        if (ROOT / ".git").exists() and shutil.which("git"):
            tracked = subprocess.run(["git", "ls-files"], cwd=ROOT, check=True, capture_output=True, text=True,
                                     timeout=60).stdout.splitlines()
            driver = re.compile(r"(^|/)vulkan\.[^/]*\.so$|\.adpkg(\.zip)?$")
            self.assertEqual([path for path in tracked if driver.search(path)], [])


if __name__ == "__main__":
    unittest.main()
