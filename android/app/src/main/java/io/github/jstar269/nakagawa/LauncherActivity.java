// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.AlertDialog;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.net.Uri;
import android.graphics.Color;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.IBinder;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.RemoteException;
import android.os.SystemClock;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.OpenableColumns;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;
import android.util.TypedValue;
import android.view.Display;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.io.Closeable;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileOutputStream;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.SynchronousQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * The launcher: SDL runs the player's main() from libmain.so (src/player/main.c) on its thread.
 * When the player starts a title, the native host layer calls {@link #startTitle}.
 *
 * <p>In an APK that bundles the on-device toolchain, the first start after an install or update
 * unpacks it on a worker thread (NakagawaHost.startToolchain). Meanwhile this activity shows the
 * files done of the total over SDL's surface, and SDL's thread waits in {@link #main} until the
 * unpack is complete, so the player never starts with a partial toolchain. Then the toolchain's
 * variables are set and handed to the native side (nativeImportEnvironment) before the player
 * starts. A failure shows its reason, Try again, and Continue without the build tools, which
 * starts the player with the variables unset; the next start unpacks again.
 */
public class LauncherActivity extends SDLActivity {
    private static volatile LauncherActivity sCurrent;
    /** The toolchain unpack the player waits for, or null; static, as SDL's thread outlives an activity. */
    private static volatile ToolchainArchive.Install sToolchain;
    private static final Object sWaitLock = new Object();
    /** SDL's thread while it waits in {@link #main}, so {@link #onDestroy} can end the wait. */
    private static Thread sWaiter;
    /** Set by {@link #onDestroy}, for a main() that had not begun to wait yet. */
    private static boolean sClosing;

    /**
     * Applies NakagawaHost's variables to the player library's own libc again
     * (src/core/nk_platform_posix.c). Its JNI_OnLoad did so when it loaded, before a toolchain
     * unpacked on this start had set its variables; under an ARM translation layer the library's
     * libc is not the one Os.setenv changes.
     */
    private static native void nativeImportEnvironment();
    static native boolean childExitedWithoutReaping(int pid);

    @SuppressWarnings("deprecation") // These calls also work on API 29.
    private boolean launcherHdr10() {
        Display display = getWindowManager().getDefaultDisplay();
        for (int type : display.getHdrCapabilities().getSupportedHdrTypes()) {
            if (type == Display.HdrCapabilities.HDR_TYPE_HDR10) return true;
        }
        return false;
    }

    // SDL 3.4.22 on Android reports the current mode but no full-screen modes.
    @SuppressWarnings("deprecation") // getDefaultDisplay also works on API 29.
    private float launcherMaxHz() {
        Display display = getWindowManager().getDefaultDisplay();
        Display.Mode current = display.getMode();
        float hz = current.getRefreshRate();
        for (Display.Mode mode : display.getSupportedModes()) {
            if (mode.getPhysicalWidth() == current.getPhysicalWidth()
                    && mode.getPhysicalHeight() == current.getPhysicalHeight()) {
                hz = Math.max(hz, mode.getRefreshRate());
            }
        }
        return hz;
    }

    /** Called by the import worker. A document ID can be opaque, and a pipe has no seekable size. */
    private byte[][] queryImportMetadata(String uri) {
        byte[][] metadata = new byte[2][];
        String[] columns = { OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE };
        try (Cursor cursor = getContentResolver().query(Uri.parse(uri), columns, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int name = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                int size = cursor.getColumnIndex(OpenableColumns.SIZE);
                if (name >= 0 && !cursor.isNull(name)) {
                    metadata[0] = cursor.getString(name).getBytes(StandardCharsets.UTF_8);
                }
                if (size >= 0 && !cursor.isNull(size)) {
                    long bytes = cursor.getLong(size);
                    if (bytes >= 0) {
                        metadata[1] = Long.toString(bytes).getBytes(StandardCharsets.US_ASCII);
                    }
                }
            }
        } catch (RuntimeException failure) {
            // A missing name or size is fine. A lost read grant must stop the open in SDL.
            if (failure instanceof SecurityException && checkUriPermission(Uri.parse(uri),
                    Process.myPid(), Process.myUid(), Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    != PackageManager.PERMISSION_GRANTED) return null;
            Log.w(NakagawaHost.TAG, "Optional document metadata is unavailable: "
                    + NakagawaHost.reason(failure));
        }
        return metadata;
    }

    // Synchronous callbacks on the collection worker. A null row checks Cancel.
    private static native boolean gameDocument(byte[][] row);

    private boolean walkGames(String address) {
        Uri tree = Uri.parse(address);
        try {
            if (!DocumentsContract.isTreeUri(tree)) {
                byte[][] metadata = queryImportMetadata(address);
                return gameDocument(new byte[][] { address.getBytes(StandardCharsets.UTF_8),
                        metadata == null ? null : metadata[0] });
            }
            NakagawaHost.keepGameFolder(tree);
            SaveDocuments docs = new SaveDocuments(getContentResolver(), tree, new CancellationSignal());
            var seen = new HashSet<String>();
            var folders = new java.util.ArrayDeque<SaveTree.Entry>();
            folders.add(docs.root());
            while (!folders.isEmpty()) {
                if (!gameDocument(null)) return false;
                SaveTree.Entry folder = folders.remove();
                if (!seen.add(folder.id)) continue;
                Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, folder.id);
                try (Cursor cursor = docs.query(children)) {
                    SaveDocuments.complete(cursor);
                    while (cursor.moveToNext()) {
                        if (!gameDocument(null)) return false;
                        SaveTree.Entry entry;
                        try {
                            entry = SaveDocuments.entry(cursor);
                            if (!entry.directory && (entry.name == null || entry.name.isEmpty()))
                                throw new IOException("Missing document name");
                        } catch (IOException | NumberFormatException bad) {
                            String name = SaveCopy.shown(cursor.getString(
                                    cursor.getColumnIndexOrThrow(Document.COLUMN_DISPLAY_NAME)));
                            if (name.isEmpty()) name = "?";
                            if (!gameDocument(new byte[][] {null, name.getBytes(StandardCharsets.UTF_8)}))
                                return false;
                            continue;
                        }
                        if (entry.directory) folders.add(entry);
                        else if (!gameDocument(new byte[][] {
                                docs.document(entry.id).toString().getBytes(StandardCharsets.UTF_8),
                                entry.name.getBytes(StandardCharsets.UTF_8) })) return false;
                    }
                    SaveDocuments.complete(cursor);
                } catch (IOException | RuntimeException denied) {
                    if (!gameDocument(new byte[][] {null, SaveCopy.shown(folder.name).getBytes(StandardCharsets.UTF_8)}))
                        return false;
                }
            }
            return true;
        } catch (IOException | RuntimeException denied) {
            return false;
        }
    }

    /** A single, complete copy of the selected tree. Provider IDs are only lookup keys.
     * The native save writer still decides ownership, replacement and backup. */
    static final class SaveTree {
        interface Source {
            Entry root() throws IOException;
            void children(String id, Visitor visitor) throws IOException;
            OpenFile open(String id, boolean hd) throws IOException;
        }

        static final class OpenFile extends FilterInputStream {
            final long length;

            OpenFile(InputStream stream, long length) {
                super(stream);
                this.length = length;
            }
        }

        /** A check that refused the save, by the word the player's card goes by
         * (player_app_save_copy_failed in src/player/player_state.c). Any other failure is "read". */
        static final class Refused extends IOException {
            final String check;

            Refused(String check, String message) {
                super(message);
                this.check = check;
            }
        }

        /** The largest file an EXDATA folder or a save can hold. */
        static final long MAX_FILE = 0xffffffffL;

        static Refused fileSize() {
            return new Refused("file-size", "EXDATA file of 4 GiB or more");
        }

        interface Visitor {
            void visit(Entry entry) throws IOException;
        }

        static final class Entry {
            final String id, name;
            final boolean directory;
            final long size;
            final long modified; // milliseconds since 1970, or 0 when the provider doesn't say

            Entry(String id, String name, boolean directory, long size, long modified) {
                this.id = id;
                this.name = name;
                this.directory = directory;
                this.size = size;
                this.modified = modified;
            }
        }

        private final int maxDepth;
        private int remainingEntries;
        private boolean hd;
        private long remainingBytes;
        private final byte[] buffer = new byte[65536];
        private final Set<String> seen = new HashSet<>();
        private volatile boolean cancelled;
        private volatile InputStream reading;
        private File prepared;
        private String result;

        SaveTree(int depth, int entries, long bytes) {
            maxDepth = depth;
            remainingEntries = entries;
            remainingBytes = bytes;
        }

        synchronized String poll() {
            return result;
        }

        synchronized void failed(String reason) {
            if (!cancelled) result = reason;
        }

        /** A worker still in flight owns its own cleanup until publication. */
        synchronized File cancel() {
            cancelled = true;
            result = null;
            File folder = prepared;
            prepared = null;
            return folder;
        }

        // Called off both UI threads. A provider may block even while closing a pipe.
        void closeInput() {
            InputStream input = reading;
            if (input != null) {
                try {
                    input.close();
                } catch (IOException | RuntimeException ignored) {
                    // The cancelled worker cannot publish its copy.
                }
            }
        }

        private void check() throws IOException {
            if (cancelled) throw new IOException("Save selection closed");
        }

        void prepare(Source source, File inbox) {
            File work = null;
            try {
                check();
                Entry root = source.root();
                if (!root.directory || root.name == null || !root.name.matches("[A-Za-z0-9_-]{1,64}")) {
                    throw new Refused("folder-name", "Select one save folder");
                }
                // EXDATA folders use the disc ID. The player checks the selected game before copying.
                hd = root.name.matches("NPJB4000[123]|ULJM05170|ULJM05277|ULJM05353");
                if (hd) {
                    remainingBytes = 4L << 30;
                    remainingEntries = 65536;
                }
                seen.add(root.id);
                try {
                    Files.createDirectories(inbox.toPath());
                    work = Files.createTempDirectory(inbox.toPath(), "pick-").toFile();
                } catch (IOException e) {
                    throw storage(e);
                }
                File save = new File(work, root.name);
                copyDirectory(source, root, save, 1);
                if (!hd && !new File(save, "PARAM.SFO").isFile()) {
                    throw new Refused("param-sfo", "Missing PARAM.SFO");
                }
                synchronized (this) {
                    check();
                    prepared = work;
                    result = save.getAbsolutePath();
                    work = null;
                }
            } catch (IOException | RuntimeException e) {
                if (!cancelled) {
                    String check = e instanceof Refused ? ((Refused) e).check : "read";
                    Log.w(NakagawaHost.TAG, "SAVE_NOT_COPIED check=" + check + " "
                            + NakagawaHost.reason(e));
                    failed("unreadable:" + check);
                }
            } finally {
                if (work != null) remove(work);
            }
        }

        private static Refused storage(IOException e) {
            Refused refused = new Refused("storage", "Cannot write the copy: " + NakagawaHost.reason(e));
            refused.initCause(e);
            return refused;
        }

        private void copyDirectory(Source source, Entry parent, File folder, int depth) throws IOException {
            check();
            if (depth > maxDepth) throw new Refused("too-large", "Too many folders in one another");
            if (!folder.mkdir()) throw new Refused("storage", "Cannot create save folder");
            source.children(parent.id, entry -> {
                check();
                String name = entry.name;
                if (--remainingEntries < 0) throw new Refused("too-large", "Too many save entries");
                if (!seen.add(entry.id)) throw new IOException("Save entry listed twice");
                if (name == null || name.isEmpty()
                        || name.equals(".") || name.equals("..") || name.indexOf('/') >= 0
                        || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0
                        || !StandardCharsets.UTF_8.newEncoder().canEncode(name)) {
                    throw new Refused("file-name", "Invalid save entry");
                }
                File child = new File(folder, name);
                if (entry.directory) copyDirectory(source, entry, child, depth + 1);
                else copyFile(source, entry, child);
            });
        }

        private static OutputStream create(File file) throws IOException {
            try {
                return Files.newOutputStream(file.toPath(), StandardOpenOption.CREATE_NEW);
            } catch (FileAlreadyExistsException e) {
                throw e;   // the provider listed one name twice, not a storage failure
            } catch (IOException e) {
                throw storage(e);
            }
        }

        private void checkSize(long size) throws Refused {
            if (hd && size > MAX_FILE) throw fileSize();
            if (size > MAX_FILE || size > remainingBytes) throw new Refused("too-large", "Save too large");
        }

        private void copyFile(Source source, Entry entry, File file) throws IOException {
            checkSize(entry.size);
            MessageDigest digest;
            try {
                digest = MessageDigest.getInstance("SHA-256");
            } catch (NoSuchAlgorithmException impossible) {
                throw new IOException(impossible);
            }
            long count = 0;
            try (OpenFile in = source.open(entry.id, hd);
                 OutputStream out = create(file)) {
                if (in == null) throw new IOException("Cannot open document");
                if (in.length >= 0 && entry.size >= 0 && in.length != entry.size) {
                    throw new Refused("changed", "Document length changed");
                }
                long expected = in.length >= 0 ? in.length : entry.size;
                checkSize(expected);
                reading = in;
                check();
                for (int n; (n = in.read(buffer)) != -1;) {
                    check();
                    if (hd && count + n > MAX_FILE) throw fileSize();
                    if (count + n > MAX_FILE || n > remainingBytes) throw new Refused("too-large", "Save too large");
                    if (n <= 0 || (expected >= 0 && n > expected - count)) {
                        throw new Refused("changed", "Unexpected save size");
                    }
                    count += n;
                    remainingBytes -= n;
                    try {
                        out.write(buffer, 0, n);
                    } catch (IOException e) {
                        throw storage(e);
                    }
                    digest.update(buffer, 0, n);
                }
                if (expected >= 0 && expected != count) throw new Refused("changed", "Incomplete document");
            } finally {
                reading = null;
            }
            byte[] received = digest.digest();
            try (InputStream local = Files.newInputStream(file.toPath())) {
                for (int n; (n = local.read(buffer)) != -1;) {
                    check();
                    digest.update(buffer, 0, n);
                }
            }
            if (!MessageDigest.isEqual(received, digest.digest())) throw new Refused("storage", "Incomplete save copy");
            // The save's date, which the game's list shows and sorts by (#5559).
            if (entry.modified > 0) file.setLastModified(entry.modified);
        }

        static void remove(File folder) {
            File[] files = folder.listFiles();
            if (files != null) {
                for (File file : files) {
                    if (file.isDirectory() && !Files.isSymbolicLink(file.toPath())) remove(file);
                    else file.delete();
                }
            }
            // A delete failure leaves only this private scratch directory for the next start.
            folder.delete();
        }
    }

    /** Copies one private file into one new folder of the tree the user picked (#4495), and reads
     * it back. A provider has no exclusive create, so another app can write there too (#4646): the
     * folder must be new and empty, a document must have the name and the ID this run was given,
     * and anything else in the folder ends the copy by name. Nothing outside is ever deleted,
     * since a document cannot be proved to hold only this run's bytes. */
    static final class SaveCopy {
        interface Target extends SaveTree.Source {
            /** Makes a document and returns its ID. */
            String create(String parent, String name, boolean directory) throws IOException;
            /** The document as the provider lists it. */
            SaveTree.Entry look(String id) throws IOException;
            OutputStream write(String id) throws IOException;
        }

        /** Ends the copy with a status of its own. */
        private static final class Refused extends IOException {
            final String status, name;

            Refused(String status, String name) {
                super(status);
                this.status = status;
                this.name = name;
            }
        }

        private final byte[] buffer = new byte[65536];
        private volatile boolean stopped;
        private volatile Closeable using;
        private String folder;    // the new folder's name, from just before it is made
        private String[] result;  // status, folder, the other document's name

        /** Null while the copy goes on. */
        synchronized String[] poll() {
            return result;
        }

        /** The first result stays. */
        synchronized void finish(String status, String other) {
            if (result == null) result = new String[] { status, folder, other };
        }

        /** Ends the copy for the caller at once; a worker inside a provider's call makes nothing more. */
        synchronized String[] stop() {
            stopped = true;
            finish(folder == null ? "cancelled" : "stopped", null);
            return result;
        }

        // Called off both UI threads, as SaveTree.closeInput is.
        void closeStream() {
            Closeable stream = using;
            if (stream != null) {
                try {
                    stream.close();
                } catch (IOException | RuntimeException ignored) {
                    // The stopped worker ends at its next check.
                }
            }
        }

        private void check() throws IOException {
            if (stopped) throw new IOException("Copy stopped");
        }

        private synchronized void making(String name) throws IOException {
            check();
            folder = name;
        }

        void run(Target target, File source, String base, String file) {
            String step = "folder";
            try (InputStream in = Files.newInputStream(source.toPath())) {
                SaveTree.Entry root = target.root();
                if (!root.directory) throw new IOException("Not a folder");
                Set<String> taken = new HashSet<>();
                target.children(root.id, entry -> {
                    check();
                    if (entry.name != null) taken.add(entry.name.toLowerCase(Locale.ROOT));
                });
                String name = base;
                for (int n = 2; taken.contains(name.toLowerCase(Locale.ROOT)); n++) name = base + "-" + n;
                making(name);
                String id = target.create(root.id, name, true);
                step = "write";  // the folder is there now, so every end from here names it
                SaveTree.Entry made = target.look(id);
                if (!made.directory || !name.equals(made.name)) {
                    if (made.name != null) making(made.name);
                    throw new Refused("name", null);
                }
                holdsOnly(target, made, null, -1);
                check();
                SaveTree.Entry copy = target.look(target.create(made.id, file, false));
                holdsOnly(target, made, copy, -1);
                if (copy.directory || !file.equals(copy.name)) throw new Refused("name", null);
                if (copy.size > 0) throw new Refused("other", copy.name);
                MessageDigest digest = MessageDigest.getInstance("SHA-256");
                long length = write(target, copy.id, in, digest);
                byte[] written = digest.digest();
                step = "compare";
                if (read(target, copy.id, digest) != length
                        || !MessageDigest.isEqual(written, digest.digest())) {
                    throw new IOException("The copy differs");
                }
                holdsOnly(target, made, copy, length);
                finish("done", null);
            } catch (Refused refused) {
                finish(refused.status, refused.name);
            } catch (IOException | NoSuchAlgorithmException | RuntimeException e) {
                finish(step, null);
            } finally {
                using = null;
            }
        }

        /** The folder lists `mine` once, under its name and size, and nothing else. */
        private void holdsOnly(Target target, SaveTree.Entry folder, SaveTree.Entry mine, long size)
                throws IOException {
            int[] found = { 0 };
            target.children(folder.id, entry -> {
                check();
                if (mine == null || !mine.id.equals(entry.id)) throw new Refused("other", entry.name);
                if (++found[0] > 1 || entry.directory != mine.directory || entry.name == null
                        || !entry.name.equals(mine.name)
                        || (size >= 0 && entry.size >= 0 && entry.size != size)) {
                    throw new IOException("The document changed");
                }
            });
            if (mine != null && found[0] == 0) throw new IOException("The document is gone");
        }

        private long write(Target target, String id, InputStream in, MessageDigest digest)
                throws IOException {
            long count = 0;
            try (OutputStream out = target.write(id)) {
                using = out;
                for (int n; (n = in.read(buffer)) != -1; count += n) {
                    check();
                    out.write(buffer, 0, n);
                    digest.update(buffer, 0, n);
                }
                out.flush();
                if (out instanceof FileOutputStream) sync(((FileOutputStream) out).getFD());
            }
            return count;
        }

        /** A failed sync fails the copy: the read back can come from memory and still match.
         * Only a provider's pipe, which cannot be synced (EINVAL), leaves it to the read back.
         * Not FileDescriptor.sync, whose exception does not say which of the two it was. */
        private static void sync(FileDescriptor file) throws IOException {
            try {
                Os.fsync(file);
            } catch (ErrnoException e) {
                if (e.errno != OsConstants.EINVAL) throw new IOException("Not on the storage", e);
            }
        }

        private long read(Target target, String id, MessageDigest digest) throws IOException {
            long count = 0;
            try (InputStream in = target.open(id, false)) {
                using = in;
                for (int n; (n = in.read(buffer)) != -1; count += n) {
                    check();
                    digest.update(buffer, 0, n);
                }
            }
            return count;
        }

        /** A provider's name for one line of the page: no control characters, at most 80 characters. */
        static String shown(String name) {
            if (name == null) return "";
            StringBuilder line = new StringBuilder();
            name.codePoints().limit(80).forEach(c -> line.appendCodePoint(Character.isISOControl(c) ? ' ' : c));
            return line.toString();
        }
    }

    private static final class SaveDocuments implements SaveCopy.Target {
        private final ContentResolver resolver;
        private final Uri tree;
        private final CancellationSignal signal;
        private static final String[] COLUMNS = {
            Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE, Document.COLUMN_FLAGS,
            Document.COLUMN_LAST_MODIFIED
        };

        SaveDocuments(ContentResolver resolver, Uri tree, CancellationSignal signal) {
            this.resolver = resolver;
            this.tree = tree;
            this.signal = signal;
        }

        private Uri document(String id) {
            return DocumentsContract.buildDocumentUriUsingTree(tree, id);
        }

        private static SaveTree.Entry entry(Cursor cursor) throws IOException {
            String id = cursor.getString(cursor.getColumnIndexOrThrow(Document.COLUMN_DOCUMENT_ID));
            String name = cursor.getString(cursor.getColumnIndexOrThrow(Document.COLUMN_DISPLAY_NAME));
            String mime = cursor.getString(cursor.getColumnIndexOrThrow(Document.COLUMN_MIME_TYPE));
            int flags = cursor.getColumnIndexOrThrow(Document.COLUMN_FLAGS);
            if (cursor.isNull(flags) || (cursor.getInt(flags) & Document.FLAG_PARTIAL) != 0) {
                throw new SaveTree.Refused("changed", "Document is not complete");
            }
            if (id == null || id.isEmpty() || mime == null || mime.isEmpty()) {
                throw new IOException("Missing document metadata");
            }
            int column = cursor.getColumnIndex(Document.COLUMN_SIZE);
            long size = column < 0 || cursor.isNull(column) ? -1 : cursor.getLong(column);
            column = cursor.getColumnIndex(Document.COLUMN_LAST_MODIFIED);
            long modified = column < 0 || cursor.isNull(column) ? 0 : cursor.getLong(column);
            return new SaveTree.Entry(id, name, Document.MIME_TYPE_DIR.equals(mime), size, modified);
        }

        private Cursor query(Uri uri) throws IOException {
            Cursor cursor = resolver.query(uri, COLUMNS, null, null, null, signal);
            if (cursor == null) throw new IOException("No document listing");
            return cursor;
        }

        private static void complete(Cursor cursor) throws IOException {
            Bundle extras = cursor.getExtras();
            if (extras.getBoolean(DocumentsContract.EXTRA_LOADING)
                    || extras.containsKey(DocumentsContract.EXTRA_ERROR)) {
                throw new IOException("Incomplete document listing");
            }
        }

        @Override
        public SaveTree.Entry root() throws IOException {
            return look(DocumentsContract.getTreeDocumentId(tree));
        }

        @Override
        public SaveTree.Entry look(String id) throws IOException {
            try (Cursor cursor = query(document(id))) {
                if (cursor.getCount() != 1 || !cursor.moveToFirst()) throw new IOException("No save folder");
                SaveTree.Entry root = entry(cursor);
                complete(cursor);
                if (!id.equals(root.id)) throw new IOException("Folder changed");
                return root;
            }
        }

        @Override
        public void children(String id, SaveTree.Visitor visitor) throws IOException {
            try (Cursor cursor = query(DocumentsContract.buildChildDocumentsUriUsingTree(tree, id))) {
                complete(cursor);
                int count = cursor.getCount();
                for (int i = 0; i < count; i++) {
                    if (!cursor.moveToNext()) throw new IOException("Incomplete folder");
                    visitor.visit(entry(cursor));
                }
                complete(cursor);
            }
        }

        @Override
        public SaveTree.OpenFile open(String id, boolean hd) throws IOException {
            AssetFileDescriptor file = resolver.openAssetFileDescriptor(document(id), "r", signal);
            if (file == null) throw new IOException("Cannot open document");
            try {
                if (hd) {
                    StructStat stat = Os.fstat(file.getFileDescriptor());
                    if (!OsConstants.S_ISREG(stat.st_mode) || stat.st_nlink != 1) {
                        throw new IOException("Cannot open document");
                    }
                    if (stat.st_size > SaveTree.MAX_FILE) throw SaveTree.fileSize();
                }
                long length = file.getLength();
                return new SaveTree.OpenFile(file.createInputStream(), length); // owns the descriptor
            } catch (ErrnoException e) {
                file.close();
                throw new IOException(e);
            } catch (IOException | RuntimeException e) {
                file.close();
                throw e;
            }
        }

        @Override
        public String create(String parent, String name, boolean directory) throws IOException {
            Uri made = DocumentsContract.createDocument(resolver, document(parent),
                    directory ? Document.MIME_TYPE_DIR : "application/zip", name);
            if (made == null) throw new IOException("No document made");
            return DocumentsContract.getDocumentId(made);
        }

        /** Not "wt": bytes another writer put in the document stay and fail the comparison. */
        @Override
        public OutputStream write(String id) throws IOException {
            AssetFileDescriptor file = resolver.openAssetFileDescriptor(document(id), "w", signal);
            if (file == null) throw new IOException("Cannot open document");
            try {
                return file.createOutputStream(); // owns the descriptor
            } catch (IOException | RuntimeException e) {
                file.close();
                throw e;
            }
        }
    }

    // A cancelled provider can outlive the card, even through activity recreation.
    // Leave room for a retry, refuse overload immediately, and never queue a copy
    // or local cleanup behind a blocked read.
    private static ExecutorService saveWorkers() {
        return new ThreadPoolExecutor(0, 2, 30, TimeUnit.SECONDS, new SynchronousQueue<>());
    }

    private static final ExecutorService sSaveCopies = saveWorkers();
    private static final ExecutorService sSaveCancels = saveWorkers();
    private static final ExecutorService sSaveCleanup = Executors.newSingleThreadExecutor();
    private static final AtomicBoolean sSweepStarted = new AtomicBoolean();
    private static final AtomicInteger sSaveCode = new AtomicInteger(0x7000);

    private static final class SaveRequest {
        final long id;
        final int code = sSaveCode.getAndUpdate(i -> i == 0x7fff ? 0x7000 : i + 1);
        final SaveTree copy;
        final CancellationSignal signal = new CancellationSignal();
        boolean awaitingResult;
        boolean copying;

        SaveRequest(long id, int depth, int entries, long bytes) {
            this.id = id;
            copy = new SaveTree(depth, entries, bytes);
        }

        void close() {
            boolean interrupt = copying && copy.poll() == null;
            File prepared = copy.cancel();
            if (prepared != null) {
                sSaveCleanup.execute(() -> SaveTree.remove(prepared));
            } else if (interrupt) {
                try {
                    sSaveCancels.execute(() -> {
                        copy.closeInput();
                        signal.cancel();
                    });
                } catch (RejectedExecutionException busy) {
                    Log.w(NakagawaHost.TAG, "Save providers are still cancelling: "
                            + NakagawaHost.reason(busy));
                }
            }
        }
    }

    private final Object mSaveLock = new Object();
    private SaveRequest mSave;
    private File mSaveInbox;

    private void startSavePicker(SaveRequest request) {
        synchronized (mSaveLock) {
            if (mSave != request) return;
            if (sCurrent != this || isFinishing() || isDestroyed()) {
                request.copy.failed("cancelled");
                return;
            }
            try {
                Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                pick.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                request.awaitingResult = true;
                startActivityForResult(pick, request.code);
            } catch (RuntimeException failure) {
                Log.w(NakagawaHost.TAG, "SAVE_PICKER_FAILED " + NakagawaHost.reason(failure));
                request.awaitingResult = false;
                request.copy.failed("unavailable");
            }
        }
    }

    /** Called by player_host_save_folder on SDL's thread. Null means pending.
     * A prepared path stays valid across both native questions until release. */
    private String saveFolder(long id, int action, int depth, int entries, long bytes) {
        synchronized (mSaveLock) {
            if (action == 1) {
                if (mSave != null || sCurrent != this) return "unavailable";
                SaveRequest request = new SaveRequest(id, depth, entries, bytes);
                mSave = request;
                runOnUiThread(() -> startSavePicker(request));
            }
            if (mSave == null || mSave.id != id) return "cancelled";
            if (action == 2) {
                mSave.close();
                mSave = null;
                return "cancelled";
            }
            if (sCurrent != this) return "cancelled";
            return mSave.copy.poll();
        }
    }

    /** Copy to a folder. Static, so a launcher Android made again during the picker finds it. */
    private static final class CopyRequest {
        final int code = sSaveCode.getAndUpdate(i -> i == 0x7fff ? 0x7000 : i + 1);
        final SaveCopy copy = new SaveCopy();
        final CancellationSignal signal = new CancellationSignal();
        final File source;
        final String folder, file;
        boolean picking = true;

        CopyRequest(File source, String folder, String file) {
            this.source = source;
            this.folder = folder;
            this.file = file;
        }

        String[] end() {
            if (!picking && copy.poll() == null) {
                try {
                    sSaveCancels.execute(() -> {
                        copy.closeStream();
                        signal.cancel();
                    });
                } catch (RejectedExecutionException busy) {
                    Log.w(NakagawaHost.TAG, "Save providers are still cancelling");
                }
            }
            return copy.stop();
        }
    }

    private static final Object sCopyLock = new Object();
    private static CopyRequest sCopy;

    /** Called by player_host_save_copy on SDL's thread, with UTF-8 names: 1 opens the picker,
     * 0 asks how the copy goes, 2 ends it. Null means it goes on; otherwise the status, the
     * folder's name and the other document's name, and the request is over. */
    private byte[][] copySave(int action, byte[] source, byte[] folder, byte[] file) {
        String[] result;
        synchronized (sCopyLock) {
            if (action == 1) {
                if (sCopy != null) sCopy.end(); // a player that ended without its release
                CopyRequest request = new CopyRequest(new File(new String(source, StandardCharsets.UTF_8)),
                        new String(folder, StandardCharsets.UTF_8), new String(file, StandardCharsets.UTF_8));
                sCopy = request;
                runOnUiThread(() -> startCopyPicker(request));
            }
            CopyRequest request = sCopy;
            if (request == null) {
                result = new String[] { "cancelled", null, null };
            } else {
                result = action == 2 ? request.end() : request.copy.poll();
                if (result == null) return null;
                sCopy = null;
            }
        }
        byte[][] answer = new byte[3][];
        for (int i = 0; i < 3; i++) answer[i] = SaveCopy.shown(result[i]).getBytes(StandardCharsets.UTF_8);
        return answer;
    }

    private void startCopyPicker(CopyRequest request) {
        if (request.copy.poll() != null) return;
        try {
            Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            pick.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
            startActivityForResult(pick, request.code);
        } catch (RuntimeException failure) {
            request.copy.finish("unavailable", null);
        }
    }

    /** True when the result was Copy to a folder's. */
    private boolean copyFolderPicked(int requestCode, int resultCode, Intent data) {
        synchronized (sCopyLock) {
            CopyRequest request = sCopy;
            if (request == null || !request.picking || requestCode != request.code) return false;
            request.picking = false;
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                request.copy.finish("cancelled", null);
                return true;
            }
            SaveDocuments documents = new SaveDocuments(getApplicationContext().getContentResolver(),
                    data.getData(), request.signal);
            try {
                sSaveCopies.execute(() ->
                        request.copy.run(documents, request.source, request.folder, request.file));
            } catch (RejectedExecutionException busy) {
                request.copy.finish("busy", null);
            }
            return true;
        }
    }

    private static final int GAME_FOLDER = 0x6fff;
    private static volatile String sGameFolder;

    // Null while the picker is open. Only the launcher thread takes the answer.
    private byte[][] gameFolder(boolean start) {
        if (start) {
            sGameFolder = null;
            runOnUiThread(() -> {
                try {
                    Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                    pick.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION |
                                  Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
                    startActivityForResult(pick, GAME_FOLDER);
                } catch (RuntimeException failure) {
                    sGameFolder = "failed";
                }
            });
        }
        String answer = sGameFolder;
        return answer == null ? null : new byte[][] {answer.getBytes(StandardCharsets.UTF_8)};
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == GAME_FOLDER) {
            sGameFolder = resultCode == RESULT_CANCELED ? "" :
                    resultCode == RESULT_OK && data != null && data.getData() != null ?
                    data.getData().toString() : "failed";
            return;
        }
        if (copyFolderPicked(requestCode, resultCode, data)) return;
        synchronized (mSaveLock) {
            SaveRequest request = mSave;
            if (request != null && request.awaitingResult && requestCode == request.code) {
                request.awaitingResult = false;
                if (resultCode == RESULT_CANCELED || sCurrent != this) {
                    request.copy.failed("cancelled");
                } else if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                    Log.w(NakagawaHost.TAG, "SAVE_PICKER_NO_FOLDER result=" + resultCode);
                    request.copy.failed("unreadable:read");
                } else {
                    SaveDocuments documents = new SaveDocuments(getApplicationContext().getContentResolver(),
                            data.getData(), request.signal);
                    File inbox = mSaveInbox;
                    try {
                        sSaveCopies.execute(() -> request.copy.prepare(documents, inbox));
                        request.copying = true;
                    } catch (RejectedExecutionException busy) {
                        Log.w(NakagawaHost.TAG, "SAVE_COPY_BUSY " + NakagawaHost.reason(busy));
                        request.copy.failed("unreadable:busy");
                    }
                }
                return;
            }
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    /** Android 13 (API 33) asks the user for notifications at run time. */
    static final String NOTIFICATIONS = "android.permission.POST_NOTIFICATIONS";
    /** Android 17 (API 37) blocks the home network for an app that targets it until the user
     *  allows Nearby devices (developer.android.com, "Local network permission"). */
    static final String LOCAL_NETWORK = "android.permission.ACCESS_LOCAL_NETWORK";
    private static final int ASK_NOTIFICATIONS = 0x5103;
    private static final int ASK_LOCAL_NETWORK = 0x5104;
    private static final String ASKED = "permissions-asked";

    /** The first Android version on which `permission` is asked for at run time. */
    static int firstAskedOn(String permission) {
        return NOTIFICATIONS.equals(permission) ? 33 : 37;
    }

    /**
     * Whether to show the sentence and Android's prompt: never yet asked here, or Android says a
     * reason would help. After a second refusal Android answers no at once without a prompt, and
     * shouldShowRequestPermissionRationale is false, so the sentence is not shown for nothing.
     */
    static boolean shouldAsk(boolean askedBefore, boolean rationale) {
        return !askedBefore || rationale;
    }

    /**
     * Whether to show the sentence now: shouldAsk, no sentence for the same permission is on
     * screen already, and the person has not answered Not now to it since the app started.
     */
    static boolean showsSentence(boolean askedBefore, boolean rationale, boolean showing,
                                 boolean notNow) {
        return !showing && !notNow && shouldAsk(askedBefore, rationale);
    }

    /**
     * Whether Android's result is the person's answer, so that ASKED may keep it (#5903). An
     * interrupted request delivers nothing. A question closed without a choice reports the
     * permission as refused, but leaves its state as it was (developer.android.com, "Notification
     * runtime permission"): shouldShowRequestPermissionRationale is false before and after. The
     * first real no turns it true, and the second turns it from true to false. A permission
     * Android blocks without a question also stays false, and so is not kept: each time a feature
     * needs it the sentence shows once, never by itself again.
     */
    static boolean answered(boolean delivered, boolean granted, boolean rationaleBefore,
                            boolean rationaleAfter) {
        return delivered && (granted || rationaleBefore || rationaleAfter);
    }

    /**
     * Whether a build state is a build starting: not running before, running now. A build's
     * later steps (every percent) are not, so a build asks at most once.
     */
    static boolean buildStarts(boolean wasRunning, boolean running) {
        return !wasRunning && running;
    }

    /** Permissions answered Not now (or the sentence closed) since the app started. UI thread. */
    private static final Set<String> sNotNow = new HashSet<>();
    /** Permissions whose sentence this launcher has on screen. UI thread. */
    private final Set<String> mShowing = new HashSet<>();
    /** Permissions Android is asking about for this launcher, each with the rationale answer from
     *  before the question. UI thread. */
    private final Map<String, Boolean> mAsking = new HashMap<>();
    /** The last build state this launcher was given. UI thread. */
    private boolean mBuildRunning;

    boolean allowed(String permission) {
        return Build.VERSION.SDK_INT < firstAskedOn(permission)
            || checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED;
    }

    /**
     * On the UI thread, at the moment a feature needs `permission`: one sentence why, then
     * Android's prompt on Continue. The feature goes on whatever the answer.
     */
    private void ask(String permission) {
        if (allowed(permission) || sCurrent != this || isFinishing() || isDestroyed()) return;
        SharedPreferences asked = getSharedPreferences(ASKED, MODE_PRIVATE);
        if (!showsSentence(asked.getBoolean(permission, false),
                           shouldShowRequestPermissionRationale(permission),
                           mShowing.contains(permission) || mAsking.containsKey(permission),
                           sNotNow.contains(permission))) {
            return;
        }
        boolean notifications = NOTIFICATIONS.equals(permission);
        finishSplash();
        mShowing.add(permission);
        new AlertDialog.Builder(this)
            .setMessage(notifications ? R.string.ask_notifications : R.string.ask_local_network)
            .setPositiveButton(R.string.ask_continue, (dialog, which) -> {
                mAsking.put(permission, shouldShowRequestPermissionRationale(permission));
                requestPermissions(new String[] { permission },
                                   notifications ? ASK_NOTIFICATIONS : ASK_LOCAL_NETWORK);
            })
            .setNegativeButton(R.string.ask_not_now, (dialog, which) -> sNotNow.add(permission))
            .setOnCancelListener(dialog -> sNotNow.add(permission))
            .setOnDismissListener(dialog -> mShowing.remove(permission))
            .show();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        if (requestCode == ASK_NOTIFICATIONS || requestCode == ASK_LOCAL_NETWORK) {
            // The player reads the answer itself (localNetworkAllowed); a refused notification
            // leaves the build's service running without one.
            String permission = requestCode == ASK_NOTIFICATIONS ? NOTIFICATIONS : LOCAL_NETWORK;
            // A launcher Android made again while the question was open knows no earlier answer. An
            // earlier no is in ASKED already.
            boolean before = Boolean.TRUE.equals(mAsking.remove(permission));
            boolean delivered = grantResults.length > 0;
            boolean granted = delivered && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            boolean answered = answered(delivered, granted, before,
                                        shouldShowRequestPermissionRationale(permission));
            if (answered) {
                getSharedPreferences(ASKED, MODE_PRIVATE).edit().putBoolean(permission, true).apply();
            }
            Log.i(NakagawaHost.TAG, "PERMISSION_ANSWERED "
                + (requestCode == ASK_NOTIFICATIONS ? "notifications" : "local network")
                + (granted ? " allowed" : answered ? " refused" : " closed"));
            return;
        }
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
    }

    /**
     * Called by player_host_build_state on SDL's thread (#5103) when a package build starts,
     * moves or ends. Setup asks for notifications after the other choices.
     */
    private void buildState(boolean running, byte[] title, int percent, int process, boolean setup) {
        String name = new String(title, StandardCharsets.UTF_8);
        runOnUiThread(() -> {
            boolean starts = buildStarts(mBuildRunning, running);
            mBuildRunning = running;
            if (starts && !setup) askBuildNotifications();
            BuildService.update(getApplicationContext(), running, name, percent, process);
        });
    }

    private void askBuildNotifications() {
        if (mBuildRunning && sCurrent == this) ask(NOTIFICATIONS);
    }

    private boolean setupNotifications(boolean show) {
        if (allowed(NOTIFICATIONS)) return false;
        if (show) runOnUiThread(this::askBuildNotifications);
        return true;
    }

    /** Called by player_host_ask_local_network on SDL's thread when Local play, or Online play
     *  with a server on the home network, is turned on. */
    private void askLocalNetwork() {
        runOnUiThread(() -> ask(LOCAL_NETWORK));
    }

    /** Called by player_host_local_network_allowed on SDL's thread. */
    private boolean localNetworkAllowed() {
        return allowed(LOCAL_NETWORK);
    }

    /* Android may hand us the splash after the first picture. Both calls run on the UI thread. */
    private static final class StartCover {
        private Runnable remove;
        private boolean finished;

        void hold(Runnable action) {
            if (finished) action.run();
            else remove = action;
        }

        void finish() {
            finished = true;
            if (remove != null) remove.run();
            remove = null;
        }
    }

    private final StartCover mSplash = new StartCover();
    private View mGround;
    private volatile long mJavaReady;
    private long mNativeMain, mWindow, mPicture, mLibrary;

    private void finishSplash() {
        runOnUiThread(() -> {
            mSplash.finish();
            if (mGround != null) {
                if (mGround.getParent() instanceof ViewGroup)
                    ((ViewGroup)mGround.getParent()).removeView(mGround);
                mGround = null;
            }
        });
    }

    /* Called on SDL's thread. A failed present can put the first picture after the library. */
    private void nativeMainStarted() { mNativeMain = SystemClock.elapsedRealtime(); }
    private void windowCreated() { mWindow = SystemClock.elapsedRealtime(); }

    private void firstPicture() {
        mPicture = SystemClock.elapsedRealtime();
        finishSplash();
        logStart();
    }

    private void libraryLoaded() {
        mLibrary = SystemClock.elapsedRealtime();
        logStart();
    }

    private void logStart() {
        if (mPicture == 0 || mLibrary == 0) return;
        long start = Process.getStartElapsedRealtime();
        Log.i(NakagawaHost.TAG, "ANDROID_START_MS process=0 java_ready=" + (mJavaReady - start)
                + " native_main=" + (mNativeMain - start) + " window=" + (mWindow - start)
                + " first_picture=" + (mPicture - start) + " library_loaded=" + (mLibrary - start));
    }

    @Override
    protected void messageboxCreateAndShow(Bundle args) {
        finishSplash();
        super.messageboxCreateAndShow(args);
    }

    private UnpackPanel mUnpackPanel;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        sCurrent = this;
        synchronized (sWaitLock) {
            sClosing = false;
        }
        // Only the starting window follows the activity behind us. Let phones turn again.
        if (!NakagawaHost.holdHandheldLandscape(this)) {
            setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
        }
        if (Build.VERSION.SDK_INT >= 31)
            getSplashScreen().setOnExitAnimationListener(view -> mSplash.hold(view::remove));
        NakagawaHost.prepare(this);
        File inbox = new File(getNoBackupFilesDir(), "save-import");
        mSaveInbox = inbox;
        if (sSweepStarted.compareAndSet(false, true)) {
            // Snapshot before the first request. Never sweep another live activity's copy.
            File[] old = inbox.listFiles();
            sSaveCleanup.execute(() -> {
                if (old != null) {
                    for (File file : old) {
                        if (file.getName().startsWith("pick-") && file.isDirectory()
                                && !Files.isSymbolicLink(file.toPath())) SaveTree.remove(file);
                    }
                }
            });
        }
        // Play mode and Import read the same declarations, even without a build toolchain.
        NakagawaHost.setenv("NK_ANDROID_ENHANCEMENTS",
                new File(NakagawaHost.appDir(this), "assets/enhancements").getAbsolutePath());
        File packageInbox = getExternalFilesDir("package-import");
        NakagawaHost.setenv("NK_ANDROID_PACKAGE_INBOX",
                packageInbox == null ? "" : packageInbox.getAbsolutePath());
        NakagawaHost.setenv("NK_ANDROID_VULKAN_1_1", NakagawaHost.vulkanAnswer(this));
        NakagawaHost.setenv("NK_ANDROID_HDR10", launcherHdr10() ? "1" : "0");
        // SDL's onCreate reports the path of the start's data as a dropped file, and the player would
        // open it. A file comes in through the launcher's own pickers only (onActivityResult), so the
        // data is dropped first. SDL reads it nowhere else.
        Intent start = getIntent();
        if (start != null) start.setData(null);
        super.onCreate(savedInstanceState);
        String unpackFailure = NakagawaHost.bundledFilesError();
        if (unpackFailure != null && !mBrokenLibraries) showBundledFilesFailure(unpackFailure);
        if (!mBrokenLibraries) NakagawaHost.sendBackToSdl(this);
        // Before onResume, where SDL starts its thread and so main().
        ToolchainArchive.Install install = NakagawaHost.startToolchain(this);
        sToolchain = install;
        if (mBrokenLibraries || unpackFailure != null || install != null) {
            finishSplash();
        } else if (mLayout != null) {
            // Cover SDL's empty surface too, including on Android 11.
            mGround = new View(this);
            mGround.setBackgroundResource(R.drawable.launcher_start);
            mLayout.addView(mGround, ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
        }
        if (install != null && mLayout != null) mUnpackPanel = new UnpackPanel(this, install);
        mJavaReady = SystemClock.elapsedRealtime();
    }

    /**
     * The bundled files (UI fonts, bundled titles) could not be unpacked: says so, with the
     * reason, and that some may be missing until the next start unpacks them again. Close ends
     * the launcher; Continue goes on with the player as it is.
     */
    private void showBundledFilesFailure(String reason) {
        new AlertDialog.Builder(this)
            .setTitle(R.string.bundled_files_failed_title)
            .setMessage(getString(R.string.bundled_files_failed, reason))
            .setPositiveButton(R.string.bundled_files_continue, null)
            .setNegativeButton(R.string.bundled_files_close, (dialog, which) -> finish())
            .setCancelable(false)
            .show();
    }

    private boolean mMusicResumed, mMusicTried, mMusicAllowed;
    private AudioFocusRequest mMusicFocus;
    private int mMusicSession;

    // SDL asks before playing the launcher track. Only the current request can resume it.
    private synchronized boolean musicFocus(boolean wanted) {
        if (!wanted || !mMusicResumed) {
            if (mMusicFocus != null) {
                getSystemService(AudioManager.class).abandonAudioFocusRequest(mMusicFocus);
                mMusicFocus = null;
            }
            mMusicTried = mMusicAllowed = false;
        } else if (!mMusicTried) {
            mMusicTried = true;
            int session = ++mMusicSession;
            AudioFocusRequest request = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN_TRANSIENT)
                    .setOnAudioFocusChangeListener(change -> musicFocusChanged(session, change)).build();
            if (getSystemService(AudioManager.class).requestAudioFocus(request)
                    == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
                mMusicFocus = request;
                mMusicAllowed = true;
            } else {
                Log.w(NakagawaHost.TAG, "Android denied launcher music focus");
            }
        }
        return mMusicAllowed;
    }

    private synchronized void musicFocusChanged(int session, int change) {
        if (session != mMusicSession || mMusicFocus == null) return;
        mMusicAllowed = change == AudioManager.AUDIOFOCUS_GAIN;
        if (change == AudioManager.AUDIOFOCUS_LOSS) mMusicFocus = null;
    }

    @Override
    protected void onResume() {
        super.onResume();
        synchronized (this) { mMusicResumed = true; }
    }

    @Override
    protected void onPause() {
        synchronized (this) {
            mMusicResumed = false;
            musicFocus(false);
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        finishSplash();
        if (sCurrent == this) sCurrent = null;
        synchronized (mSaveLock) {
            // An unpublished copy cannot be in use by the native save writer.
            if (mSave != null && mSave.copy.poll() == null) {
                mSave.close();
                mSave = null;
            }
        }
        if (mUnpackPanel != null) mUnpackPanel.close();
        // SDL's onDestroy asks the player's main() to quit; a main() still waiting for the unpack
        // has not started it, so it is told here instead.
        synchronized (sWaitLock) {
            sClosing = true;
            if (sWaiter != null) sWaiter.interrupt();
        }
        super.onDestroy();
        // SDL has stopped the player. A worker still reading from a provider cleans up itself.
        synchronized (mSaveLock) {
            if (mSave != null) mSave.close();
            mSave = null;
        }
    }

    /**
     * On SDL's thread: waits for the toolchain unpack, if one is going on. Once it is complete,
     * sets the toolchain's variables, then hands them to the native side, then runs the player;
     * when the user went on without it, runs the player with them unset.
     */
    @Override
    protected void main() {
        ToolchainArchive.Install install = sToolchain;
        if (install != null) {
            boolean ended = false;
            synchronized (sWaitLock) {
                if (sClosing) ended = true;  // onDestroy came before this wait began
                sWaiter = Thread.currentThread();
            }
            try {
                if (!ended && !install.awaitReady(() -> NakagawaHost.setToolchainEnvironment(this),
                                                  LauncherActivity::nativeImportEnvironment)) {
                    Log.w(NakagawaHost.TAG, "TOOLCHAIN_UNAVAILABLE: the player starts without the build tools");
                }
            } catch (InterruptedException e) {
                ended = true;
            } finally {
                synchronized (sWaitLock) {
                    sWaiter = null;
                    // An interrupt that came after the wait ended still means the activity is going.
                    if (Thread.interrupted()) ended = true;
                }
            }
            if (ended) {
                Log.i(NakagawaHost.TAG, "TOOLCHAIN_WAIT_ENDED: the launcher closed before the unpack finished");
                return;
            }
        }
        try {
            super.main();
        } finally {
            finishSplash();
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (mUnpackPanel != null && mUnpackPanel.key(event)) return true;
        return super.dispatchKeyEvent(event);
    }

    /** SDL asks for every rotation for the player's window; a handheld held one way up keeps its own. */
    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        if (!NakagawaHost.holdHandheldLandscape(this)) super.setOrientationBis(w, h, resizable, hint);
    }

    /** SDL's surface, without its accelerometer request on a device that has none. */
    @Override
    protected SDLSurface createSDLSurface(Context context) {
        return new NakagawaHost.Surface(context);
    }

    @Override
    protected String[] getLibraries() {
        return new String[] { "SDL3", "main" };
    }

    @Override
    protected String getMainFunction() {
        return "main";
    }

    @Override
    protected String[] getArguments() {
        return new String[0];
    }

    /** The launcher window that is open now, or null: AppUpdate asks Android from it. */
    static LauncherActivity current() {
        return sCurrent;
    }

    /**
     * Starts one title's runtime in the ":title" process (TitleActivity). Called from native code
     * (nk_platform_spawn_process) with what a desktop launch passes to its child: the runtime's
     * library path in place of the executable, the arguments after argv[0], KEY=VALUE environment
     * entries, the working directory and the run-log path (either may be null). {@code launch} is
     * this launch's number when the title needs the shared Memory Stick's lock, 0 when it does not.
     */
    public static boolean startTitle(String library, String[] args, String[] env, String cwd,
                                     String logPath, int launch) {
        LauncherActivity launcher = sCurrent;
        if (launcher == null) return false;
        Intent intent = new Intent(launcher,
                TitleActivity.entry(NakagawaHost.deviceLandscape(launcher)));
        intent.putExtra(TitleActivity.EXTRA_LIBRARY, library);
        intent.putExtra(TitleActivity.EXTRA_ARGS, args);
        intent.putExtra(TitleActivity.EXTRA_ENV, env);
        if (cwd != null) intent.putExtra(TitleActivity.EXTRA_CWD, cwd);
        if (logPath != null) intent.putExtra(TitleActivity.EXTRA_LOG, logPath);
        if (launch != 0) {
            Bundle lock = new Bundle();
            lock.putBinder(StickLock.KEY, new StickLock(launch));
            intent.setAction(StickLock.KEY).putExtras(lock);
        }
        Log.i(NakagawaHost.TAG, "TITLE_START library=" + library + " args=" + args.length);
        launcher.runOnUiThread(() -> launcher.startActivity(intent));
        return true;
    }

    /** The locked descriptor kept for the title of this launch, now the caller's to close, or -1. */
    private static native int takeStickLock(int launch);

    /**
     * Hands the shared Memory Stick's lock to the title of one launch (#3919). Android refuses a
     * file descriptor in an activity's intent, so the intent carries this Binder, and the title
     * asks it for the descriptor, once, before it loads any game code. The stick stays held until
     * the title's process ends too, even if Android ends the launcher's first.
     */
    static final class StickLock extends Binder {
        static final int TAKE = IBinder.FIRST_CALL_TRANSACTION;
        /** Also the intent's action, so a title that lost the Binder still knows it needs the lock. */
        static final String KEY = "io.github.jstar269.nakagawa.STICK_LOCK";
        private final int mLaunch;

        StickLock(int launch) {
            mLaunch = launch;
        }

        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                throws RemoteException {
            if (code != TAKE) return super.onTransact(code, data, reply, flags);
            if (reply == null || getCallingUid() != Process.myUid()) return false;
            int fd = takeStickLock(mLaunch);
            if (fd < 0) return false;
            try (ParcelFileDescriptor lock = ParcelFileDescriptor.adoptFd(fd)) {
                reply.writeFileDescriptor(lock.getFileDescriptor());   // the reply has its own duplicate
            } catch (IOException e) {
                Log.w(NakagawaHost.TAG, "The stick lock's descriptor did not close", e);
            }
            return true;
        }
    }

    /**
     * The unpack's progress over SDL's surface: a bar and "N of M files". On a failure: its
     * reason, that building on the device is unavailable until an unpack succeeds, and two
     * buttons, Try again and Continue without the build tools. A touch presses either; the arrow
     * keys, Tab or a controller's D-pad move between them, and Enter or the A button presses the
     * focused one. Light text on a near-black ground, as the player's own screens
     * (ACCESSIBILITY.md). It goes away when the unpack is complete or skipped.
     */
    private static final class UnpackPanel {
        private final LauncherActivity activity;
        private final ToolchainArchive.Install install;
        private final LinearLayout panel;
        private final ProgressBar bar;
        private final TextView detail;
        private final LinearLayout actions;
        private final Button retry;
        private final Button skip;
        private final AtomicBoolean posted = new AtomicBoolean();
        private boolean closed;

        UnpackPanel(LauncherActivity activity, ToolchainArchive.Install install) {
            this.activity = activity;
            this.install = install;
            int pad = dp(32);
            panel = new LinearLayout(activity);
            panel.setOrientation(LinearLayout.VERTICAL);
            panel.setGravity(Gravity.CENTER);
            panel.setBackgroundColor(Color.rgb(0x10, 0x10, 0x14));
            panel.setPadding(pad, pad, pad, pad);
            panel.setClickable(true);  // the surface below takes no touches meanwhile
            TextView title = text(activity.getString(R.string.toolchain_unpack_title), 22);
            bar = new ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal);
            detail = text("", 16);
            retry = new Button(activity);
            retry.setText(R.string.toolchain_unpack_retry);
            retry.setOnClickListener(v -> NakagawaHost.retryToolchain(install));
            skip = new Button(activity);
            skip.setText(R.string.toolchain_unpack_skip);
            skip.setOnClickListener(v -> NakagawaHost.skipToolchain(install));
            actions = new LinearLayout(activity);
            actions.setOrientation(LinearLayout.HORIZONTAL);
            actions.setGravity(Gravity.CENTER);
            actions.addView(retry);
            actions.addView(skip);
            panel.addView(title);
            panel.addView(bar, new LinearLayout.LayoutParams(dp(360), ViewGroup.LayoutParams.WRAP_CONTENT));
            panel.addView(detail);
            panel.addView(actions);
            mLayout.addView(panel, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
            // Told on the worker thread, once per file: one redraw at a time is queued.
            install.setListener(status -> {
                if (posted.compareAndSet(false, true)) {
                    activity.runOnUiThread(() -> {
                        posted.set(false);
                        show(install.status());
                    });
                }
            });
            show(install.status());
        }

        private void show(ToolchainArchive.Status status) {
            if (closed) return;
            switch (status.state) {
                case DONE:
                case SKIPPED:
                    close();
                    break;
                case FAILED:
                    bar.setVisibility(View.GONE);
                    // Announced once, on the failure, not on each of the thousands of progress
                    // steps; the reason and the note are one text, so both are read.
                    detail.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
                    detail.setText(activity.getString(R.string.toolchain_unpack_failed, status.error) + "\n\n"
                        + activity.getString(R.string.toolchain_unpack_unavailable));
                    actions.setVisibility(View.VISIBLE);
                    retry.requestFocus();
                    break;
                default:  // IDLE before a retry starts, RUNNING
                    bar.setVisibility(View.VISIBLE);
                    detail.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_NONE);
                    actions.setVisibility(View.GONE);
                    bar.setIndeterminate(status.total == 0);
                    if (status.total == 0) {
                        detail.setText(R.string.toolchain_unpack_counting);
                    } else {
                        bar.setMax(status.total);
                        bar.setProgress(status.done);
                        detail.setText(activity.getString(R.string.toolchain_unpack_progress, status.done, status.total));
                    }
                    break;
            }
        }

        /**
         * While the failure's buttons show: a direction key or Tab moves the focus to the other
         * button, and a confirm key presses the focused one (Try again unless Continue has it).
         * SDL's surface can take the focus back, so the keys are handled here, not left to it.
         * Returns whether the key was used.
         */
        boolean key(KeyEvent event) {
            if (closed || actions.getVisibility() != View.VISIBLE) return false;
            switch (event.getKeyCode()) {
                case KeyEvent.KEYCODE_DPAD_LEFT:
                case KeyEvent.KEYCODE_DPAD_RIGHT:
                case KeyEvent.KEYCODE_DPAD_UP:
                case KeyEvent.KEYCODE_DPAD_DOWN:
                case KeyEvent.KEYCODE_TAB:
                    if (event.getAction() == KeyEvent.ACTION_DOWN) (retry.isFocused() ? skip : retry).requestFocus();
                    return true;
                case KeyEvent.KEYCODE_DPAD_CENTER:
                case KeyEvent.KEYCODE_ENTER:
                case KeyEvent.KEYCODE_NUMPAD_ENTER:
                case KeyEvent.KEYCODE_SPACE:
                case KeyEvent.KEYCODE_BUTTON_A:
                    if (event.getAction() == KeyEvent.ACTION_UP) (skip.isFocused() ? skip : retry).performClick();
                    return true;
                default:
                    return false;
            }
        }

        void close() {
            if (closed) return;
            closed = true;
            install.setListener(null);
            ViewGroup parent = (ViewGroup) panel.getParent();
            if (parent != null) parent.removeView(panel);
            if (activity.mUnpackPanel == this) activity.mUnpackPanel = null;
        }

        private TextView text(String value, int sp) {
            TextView view = new TextView(activity);
            view.setText(value);
            view.setTextColor(Color.rgb(0xF0, 0xF0, 0xF2));
            view.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
            view.setGravity(Gravity.CENTER);
            view.setPadding(0, dp(8), 0, dp(8));
            return view;
        }

        private int dp(int value) {
            return Math.round(value * activity.getResources().getDisplayMetrics().density);
        }
    }
}
