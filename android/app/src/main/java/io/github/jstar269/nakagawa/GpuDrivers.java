// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2027 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.io.StringWriter;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Properties;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.CRC32;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipFile;

/**
 * The graphics driver a player added (#6474, docs/ANDROID_GPU_DRIVER.md): checks and unpacks its ZIP,
 * keeps the choice between it and the built-in one, and goes back to the built-in one after a start
 * that failed. It uses no Android class, so tools/test_android_gpu_driver.py runs all of it on a PC.
 *
 * <p>Its folder holds driver/ (the libraries and their record) and three marks, each there or not:
 * use, the player chose the added driver; trying, a game is starting with it; failed, the last start
 * with it did not work, with the reason in it, or nothing when the game just ended. A file that is
 * missing always means the built-in driver. While a file is added there are two more folders: incoming/,
 * with the file, and previous/, with the driver from before.
 */
final class GpuDrivers {
    /** Why a file was not added. The page has a sentence for each. */
    enum Refusal {
        TOO_BIG, BAD_ZIP, NO_DESCRIPTION, NEWER_ANDROID, OTHER_PROCESSOR, BAD_LIBRARY, PAGE_SIZE, NOT_A_DRIVER
    }

    static final class RefusedException extends IOException {
        private static final long serialVersionUID = 1;
        final Refusal reason;

        RefusedException(Refusal reason, String detail) {
            super(detail);
            this.reason = reason;
        }
    }

    static final class Driver {
        final File folder;
        final String library;
        /** What the page shows: the name and version from its file. */
        final String name;

        Driver(File folder, Properties record) {
            this.folder = folder;
            library = record.getProperty("library", "");
            name = record.getProperty("name", "");
        }
    }

    /** What a game's start came to. The player is told of STOPPED and FAILED; the game uses the built-in driver. */
    enum Start { BUILT_IN, ADDED, STOPPED, FAILED }

    /** Loads a driver into this process; returns null, or why it could not. */
    interface Loader {
        String load(Driver driver);
    }

    /** Mesa's driver is about 10 MB unpacked; a maker's own, with its shader compiler, about 100 MB. */
    static final long MAX_ZIP = 64L << 20;
    static final long MAX_UNPACKED = 256L << 20;
    static final int MAX_FILES = 64;
    private static final int MAX_DESCRIPTION = 64 << 10;

    private static final Pattern LIBRARY = Pattern.compile("[A-Za-z0-9._+-]{1,100}\\.so");
    private static final int AARCH64 = 183;

    private final File folder;
    private final File driver;
    private final File incoming;
    private final File previous;
    private final File use;
    private final File trying;
    private final File failed;
    private final int sdk;
    private final long pageSize;

    GpuDrivers(File folder, int sdk, long pageSize) {
        this.folder = folder;
        this.sdk = sdk;
        this.pageSize = pageSize;
        driver = new File(folder, "driver");
        incoming = new File(folder, "incoming");
        previous = new File(folder, "previous");
        use = new File(folder, "use");
        trying = new File(folder, "trying");
        failed = new File(folder, "failed");
    }

    /**
     * Whether a launch plays in Authentic, from the two variables nk_launch.c always sends for it. One
     * that names neither counts as Authentic: every option is off there.
     */
    static boolean authentic(String ace, String timing) {
        return (ace == null || ace.isEmpty() || ace.equals("off")) && !"1".equals(timing);
    }

    /** The mark that a game is starting with the added driver; gone once the game has shown pictures. */
    File trying() {
        return trying;
    }

    /** The added driver, or null. */
    Driver added() {
        Properties record = new Properties();
        try (InputStream in = new FileInputStream(new File(driver, "record"))) {
            record.load(in);
        } catch (IOException | IllegalArgumentException e) {
            return null;
        }
        Driver found = new Driver(driver, record);
        return LIBRARY.matcher(found.library).matches() && new File(driver, found.library).isFile() ? found : null;
    }

    /** Whether the next game starts with the added driver. */
    boolean chosen() {
        return use.exists() && added() != null;
    }

    void choose(boolean addedDriver) throws IOException {
        if (addedDriver) {
            Files.deleteIfExists(failed.toPath());
            mark(use);
        } else {
            Files.deleteIfExists(use.toPath());
        }
    }

    /**
     * Why the last start with the added driver went back to the built-in one: "" when the game just
     * ended, null for none.
     */
    String failure() {
        return failed.exists() ? ToolchainArchive.readText(failed) : null;
    }

    /** Leaves {@code file} as a mark. One that could not be saved whole is no mark. */
    private static void mark(File file) throws IOException {
        try {
            ToolchainArchive.writeText(file, "");
        } catch (IOException e) {
            file.delete();
            throw e;
        }
    }

    /** Whether a start could leave its mark now. While it can't, no game uses the added driver. */
    boolean canMark() {
        File check = new File(folder, "check");
        try {
            mark(check);
            Files.deleteIfExists(check.toPath());
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    void remove() throws IOException {
        clearMarks();
        for (File tree : new File[] {previous, driver, incoming}) ToolchainArchive.deleteTree(tree);
    }

    private void clearMarks() throws IOException {
        for (File mark : new File[] {use, trying, failed}) Files.deleteIfExists(mark.toPath());
    }

    /**
     * Clears what an {@link #add} that was stopped left: the driver from before comes back, unless the
     * new one is in its place already. Call it only while no file is being added.
     */
    void tidy() throws IOException {
        restore();
        ToolchainArchive.deleteTree(previous);
        ToolchainArchive.deleteTree(incoming);
    }

    private void restore() throws IOException {
        if (!driver.exists() && previous.exists()) {
            Files.move(previous.toPath(), driver.toPath(), StandardCopyOption.ATOMIC_MOVE);
        }
    }

    /**
     * Adds the driver in the ZIP that {@code in} gives, in place of the one there. The choice goes back
     * to the built-in driver: each added driver is the player's to turn on. After a refusal, the driver
     * and the choice from before are untouched. Wherever this is stopped, one whole driver is left, the
     * old or the new, and the new one is never chosen.
     */
    void add(InputStream in) throws IOException {
        tidy();
        Files.createDirectories(incoming.toPath());
        try {
            File zip = new File(incoming, "driver.zip");
            try (OutputStream out = new FileOutputStream(zip)) {
                copy(in, out, MAX_ZIP, null);
            }
            File fresh = new File(incoming, "driver");
            unpack(zip, fresh);
            if (driver.exists()) Files.move(driver.toPath(), previous.toPath(), StandardCopyOption.ATOMIC_MOVE);
            clearMarks();
            Files.move(fresh.toPath(), driver.toPath(), StandardCopyOption.ATOMIC_MOVE);
        } finally {
            tidy();
        }
    }

    /**
     * A start that left its mark did not get as far as showing pictures: the built-in driver from now
     * on. Returns whether there was one. Call it only while no game runs.
     */
    boolean settle() throws IOException {
        if (!trying.exists()) return false;
        giveUp("");
        return true;
    }

    private void giveUp(String reason) throws IOException {
        ToolchainArchive.writeText(failed, reason);
        Files.deleteIfExists(use.toPath());
        Files.deleteIfExists(trying.toPath());   // last: whatever stops this, the next start does it again
    }

    /**
     * Called once as a game starts. The mark is on storage before {@code loader} runs, so a driver that
     * ends the process, or the whole device, is not used for the next start.
     */
    Start begin(boolean authentic, Loader loader) throws IOException {
        if (settle()) return Start.STOPPED;
        if (authentic || !use.exists()) return Start.BUILT_IN;
        restore();
        Driver chosen = added();
        if (chosen == null) return Start.BUILT_IN;
        mark(trying);
        // The page runs in another process. An add that ended meanwhile took the choice back first.
        if (!use.exists()) {
            Files.deleteIfExists(trying.toPath());
            return Start.BUILT_IN;
        }
        String reason = loader.load(chosen);
        if (reason == null) return Start.ADDED;
        giveUp(reason);
        return Start.FAILED;
    }

    private void unpack(File file, File to) throws IOException {
        Files.createDirectory(to.toPath());
        try (ZipFile zip = new ZipFile(file)) {
            Map<String, ZipEntry> entries = new LinkedHashMap<>();
            for (Enumeration<? extends ZipEntry> all = zip.entries(); all.hasMoreElements();) {
                ZipEntry entry = all.nextElement();
                String name = entry.getName();
                // Nothing is written by such a name. A file that holds one is not what it says it is.
                if (!staysInside(name)) throw new RefusedException(Refusal.BAD_ZIP, "a name leaves its folder");
                if (entries.put(name, entry) != null) throw new RefusedException(Refusal.BAD_ZIP, "a name comes twice");
                if (entries.size() > MAX_FILES) throw new RefusedException(Refusal.TOO_BIG, "too many files");
            }
            Properties record = describe(zip, entries);
            long left = MAX_UNPACKED;
            for (ZipEntry entry : entries.values()) {
                String name = entry.getName();
                if (name.indexOf('/') >= 0 || !name.endsWith(".so")) continue;   // a folder, or a text
                if (!LIBRARY.matcher(name).matches()) {
                    throw new RefusedException(Refusal.BAD_LIBRARY, "a library's name");
                }
                File library = new File(to, name);
                try (FileOutputStream out = new FileOutputStream(library)) {
                    // Before its content is there, as Android asks: nothing else ever could write to it.
                    if (!library.setReadOnly()) throw new IOException("cannot make " + name + " read-only");
                    left -= copy(zip, entry, out, left);
                    out.getFD().sync();
                }
                checkLibrary(library, name.equals(record.getProperty("library")));
            }
            StringWriter text = new StringWriter();
            record.store(text, null);
            ToolchainArchive.writeText(new File(to, "record"), text.toString());
        } catch (ZipException | EOFException | IllegalArgumentException e) {
            throw new RefusedException(Refusal.BAD_ZIP, String.valueOf(e.getMessage()));
        }
    }

    private static boolean staysInside(String name) {
        if (name.startsWith("/") || name.indexOf('\\') >= 0 || name.indexOf(':') >= 0) return false;
        for (int i = 0; i < name.length(); i++) if (name.charAt(i) < 0x20) return false;
        return !Pattern.compile("/").splitAsStream(name).anyMatch(".."::equals);
    }

    /** meta.json: the fields that say what the driver is, which library it is, and the Android it needs. */
    private Properties describe(ZipFile zip, Map<String, ZipEntry> entries) throws IOException {
        ZipEntry entry = entries.get("meta.json");
        if (entry == null) throw new RefusedException(Refusal.NO_DESCRIPTION, "no meta.json");
        ByteArrayOutputStream text = new ByteArrayOutputStream();
        copy(zip, entry, text, MAX_DESCRIPTION);
        Map<String, Object> meta = new Json(new String(text.toByteArray(), StandardCharsets.UTF_8)).document();
        String name = text(meta.get("name"));
        Object library = meta.get("libraryName");
        Object minimum = meta.get("minApi");
        if (!Double.valueOf(1).equals(meta.get("schemaVersion")) || name.isEmpty()
                || !(minimum instanceof Double) || !(library instanceof String)
                || !LIBRARY.matcher((String) library).matches() || !entries.containsKey(library)) {
            throw new RefusedException(Refusal.NO_DESCRIPTION, "a field of meta.json");
        }
        if ((Double) minimum > sdk) throw new RefusedException(Refusal.NEWER_ANDROID, "needs API " + minimum);
        String version = text(meta.get("driverVersion"));
        Properties record = new Properties();
        record.setProperty("library", (String) library);
        record.setProperty("name", name + (version.isEmpty() ? "" : " (" + version + ")"));
        return record;
    }

    /**
     * A text of the file's for the page: one line, without characters that could hide or turn round the
     * rest. "" for a field that is missing or no text.
     */
    private static String text(Object field) {
        if (!(field instanceof String)) return "";
        String shown = ((String) field).replaceAll("[\\p{Cntrl}\\p{Cf}\\p{Zl}\\p{Zp}]", "").trim();
        return shown.length() > 80 ? shown.substring(0, 80) : shown;
    }

    /** The ELF file's own headers (elf(5)): what Android's linker would refuse, said before a game starts. */
    private void checkLibrary(File library, boolean main) throws IOException {
        try (RandomAccessFile file = new RandomAccessFile(library, "r")) {
            ByteBuffer head = part(file, 0, 64);
            if (head.getInt(0) != 0x464c457f) throw new RefusedException(Refusal.BAD_LIBRARY, "not an ELF file");
            if (head.get(4) != 2 || head.get(5) != 1 || head.getShort(18) != AARCH64) {
                throw new RefusedException(Refusal.OTHER_PROCESSOR, "machine " + head.getShort(18));
            }
            int count = head.getShort(56);
            if (head.getShort(16) != 3 || head.getShort(54) != 56 || count < 1 || count > 64) {
                throw new RefusedException(Refusal.BAD_LIBRARY, "not a shared library");
            }
            ByteBuffer headers = part(file, head.getLong(32), count * 56);
            List<long[]> loaded = new ArrayList<>();
            ByteBuffer dynamic = null;
            for (int at = 0; at < count * 56; at += 56) {
                int type = headers.getInt(at);
                long offset = headers.getLong(at + 8);
                long address = headers.getLong(at + 16);
                long size = headers.getLong(at + 32);
                if (type == 2) dynamic = part(file, offset, size);
                if (type != 1) continue;
                long align = headers.getLong(at + 48);
                if (offset < 0 || size < 0 || offset > file.length() - size || size > headers.getLong(at + 40)) {
                    throw new RefusedException(Refusal.BAD_LIBRARY, "a part is cut off");
                }
                if ((headers.getInt(at + 4) & 3) == 3) {
                    throw new RefusedException(Refusal.BAD_LIBRARY, "code that can be written to");
                }
                if (align > 1 && (Long.bitCount(align) != 1 || (offset - address) % align != 0)) {
                    throw new RefusedException(Refusal.BAD_LIBRARY, "a part is out of place");
                }
                if (align < pageSize) {
                    throw new RefusedException(Refusal.PAGE_SIZE, "alignment " + align + ", pages of " + pageSize);
                }
                loaded.add(new long[] {offset, address, size});
            }
            if (loaded.isEmpty() || dynamic == null) throw new RefusedException(Refusal.BAD_LIBRARY, "nothing to load");
            // HMI is the one name Android's libvulkan.so asks a driver for (HAL_MODULE_INFO_SYM).
            if (main && !names(file, loaded, dynamic).contains("HMI\0")) {
                throw new RefusedException(Refusal.NOT_A_DRIVER, "no HMI");
            }
        }
    }

    /** The library's dynamic string table, which holds each name it gives. */
    private static String names(RandomAccessFile file, List<long[]> loaded, ByteBuffer dynamic) throws IOException {
        long address = 0;
        long size = 0;
        for (int at = 0; at + 16 <= dynamic.limit(); at += 16) {
            if (dynamic.getLong(at) == 5) address = dynamic.getLong(at + 8);   // DT_STRTAB
            if (dynamic.getLong(at) == 10) size = dynamic.getLong(at + 8);     // DT_STRSZ
        }
        for (long[] segment : loaded) {
            if (address >= segment[1] && address - segment[1] < segment[2]) {
                return new String(part(file, address - segment[1] + segment[0], size).array(),
                        StandardCharsets.ISO_8859_1);
            }
        }
        return "";
    }

    private static ByteBuffer part(RandomAccessFile file, long offset, long size) throws IOException {
        if (offset < 0 || size < 0 || size > 16 << 20 || offset > file.length() - size) {
            throw new RefusedException(Refusal.BAD_LIBRARY, "a part is cut off");
        }
        byte[] bytes = new byte[(int) size];
        file.seek(offset);
        file.readFully(bytes);
        return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static long copy(ZipFile zip, ZipEntry entry, OutputStream out, long most) throws IOException {
        CRC32 sum = new CRC32();   // ZipFile does not compare it
        long size;
        try (InputStream in = zip.getInputStream(entry)) {
            size = copy(in, out, most, sum);
        }
        if (sum.getValue() != entry.getCrc()) throw new RefusedException(Refusal.BAD_ZIP, "a file is damaged");
        return size;
    }

    /** Counts what really arrives: the sizes a ZIP names are only what its maker wrote there. */
    private static long copy(InputStream in, OutputStream out, long most, CRC32 sum) throws IOException {
        byte[] buffer = new byte[1 << 16];
        long size = 0;
        for (int n; (n = in.read(buffer)) > 0; ) {
            size += n;
            if (size > most) throw new RefusedException(Refusal.TOO_BIG, "more than " + most + " bytes");
            if (sum != null) sum.update(buffer, 0, n);
            out.write(buffer, 0, n);
        }
        return size;
    }

    /**
     * One JSON object (RFC 8259). Android's own org.json sets no limit on depth, and the Java of the PC
     * the tests run on has none.
     */
    private static final class Json {
        private static final Pattern PLAIN = Pattern.compile(
                "true|false|null|(-?(?:0|[1-9][0-9]{0,17})(?:\\.[0-9]{1,18})?(?:[eE][+-]?[0-9]{1,3})?)");
        private final String text;
        private int at;

        Json(String text) {
            this.text = text.startsWith("\ufeff") ? text.substring(1) : text;
        }

        Map<String, Object> document() throws RefusedException {
            Map<String, Object> fields = new HashMap<>();
            if (next() != '{') throw bad();
            fields(fields, '}', 0);
            if (!text.substring(at).trim().isEmpty()) throw bad();
            return fields;
        }

        /** A String, a Double, a Boolean (null is false), or an empty list for the object or array nobody reads. */
        private Object value(int depth) throws RefusedException {
            char c = next();
            if (c == '"') return string();
            if (c == '{' || c == '[') {
                if (depth == 8) throw bad();
                fields(new HashMap<>(), c == '{' ? '}' : ']', depth + 1);
                return Collections.emptyList();
            }
            Matcher plain = PLAIN.matcher(text).region(at - 1, text.length());
            if (!plain.lookingAt()) throw bad();
            at = plain.end();
            return plain.group(1) == null ? Boolean.valueOf(plain.group()) : Double.valueOf(plain.group(1));
        }

        private void fields(Map<String, Object> to, char end, int depth) throws RefusedException {
            char c = next();
            if (c == end) return;
            at--;
            do {
                String name = String.valueOf(to.size());   // an array's
                if (end == '}') {
                    if (next() != '"') throw bad();
                    name = string();
                    if (next() != ':') throw bad();
                }
                if (to.put(name, value(depth)) != null) throw bad();
                c = next();
            } while (c == ',');
            if (c != end) throw bad();
        }

        /** The next character that is not a space; at moves past it. */
        private char next() throws RefusedException {
            while (at < text.length() && " \t\r\n".indexOf(text.charAt(at)) >= 0) at++;
            return take();
        }

        private char take() throws RefusedException {
            if (at == text.length()) throw bad();
            return text.charAt(at++);
        }

        private String string() throws RefusedException {
            StringBuilder out = new StringBuilder();
            for (char c = take(); c != '"'; c = take()) {
                if (c < 0x20) throw bad();
                if (c == '\\') {
                    c = take();
                    int known = "\"\\/bfnrt".indexOf(c);
                    if (known >= 0) {
                        c = "\"\\/\b\f\n\r\t".charAt(known);
                    } else if (c == 'u') {
                        int code = 0;
                        for (int i = 0; i < 4; i++) {
                            int digit = Character.digit(take(), 16);
                            if (digit < 0) throw bad();
                            code = code * 16 + digit;
                        }
                        c = (char) code;
                    } else {
                        throw bad();
                    }
                }
                out.append(c);
            }
            return out.toString();
        }

        private RefusedException bad() {
            return new RefusedException(Refusal.NO_DESCRIPTION, "meta.json is not JSON at " + at);
        }
    }
}
