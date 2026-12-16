// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.app.AlertDialog;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.res.AssetFileDescriptor;
import android.database.Cursor;
import android.net.Uri;
import android.graphics.Color;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.OpenableColumns;
import android.util.Log;
import android.util.TypedValue;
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

import java.io.File;
import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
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
            Log.w(NakagawaHost.TAG, "Optional document metadata is unavailable");
        }
        return metadata;
    }

    /** A single, complete copy of the selected tree. Provider IDs are only lookup keys.
     * The native save writer still decides ownership, replacement and backup. */
    static final class SaveTree {
        interface Source {
            Entry root() throws IOException;
            void children(String id, Visitor visitor) throws IOException;
            OpenFile open(String id) throws IOException;
        }

        static final class OpenFile extends FilterInputStream {
            final long length;

            OpenFile(InputStream stream, long length) {
                super(stream);
                this.length = length;
            }
        }

        interface Visitor {
            void visit(Entry entry) throws IOException;
        }

        static final class Entry {
            final String id, name;
            final boolean directory;
            final long size;

            Entry(String id, String name, boolean directory, long size) {
                this.id = id;
                this.name = name;
                this.directory = directory;
                this.size = size;
            }
        }

        private final int maxDepth;
        private int remainingEntries;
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
                    throw new IOException("Select one save folder");
                }
                seen.add(root.id);
                Files.createDirectories(inbox.toPath());
                work = Files.createTempDirectory(inbox.toPath(), "pick-").toFile();
                File save = new File(work, root.name);
                copyDirectory(source, root, save, 1);
                if (!new File(save, "PARAM.SFO").isFile()) throw new IOException("Missing PARAM.SFO");
                synchronized (this) {
                    check();
                    prepared = work;
                    result = save.getAbsolutePath();
                    work = null;
                }
            } catch (IOException | RuntimeException e) {
                failed("unreadable");
            } finally {
                if (work != null) remove(work);
            }
        }

        private void copyDirectory(Source source, Entry parent, File folder, int depth) throws IOException {
            check();
            if (depth > maxDepth || !folder.mkdir()) throw new IOException("Cannot create save folder");
            source.children(parent.id, entry -> {
                check();
                String name = entry.name;
                if (--remainingEntries < 0 || !seen.add(entry.id) || name == null || name.isEmpty()
                        || name.equals(".") || name.equals("..") || name.indexOf('/') >= 0
                        || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0
                        || !StandardCharsets.UTF_8.newEncoder().canEncode(name)) {
                    throw new IOException("Invalid save entry");
                }
                File child = new File(folder, name);
                if (entry.directory) copyDirectory(source, entry, child, depth + 1);
                else copyFile(source, entry, child);
            });
        }

        private void copyFile(Source source, Entry entry, File file) throws IOException {
            if (entry.size > remainingBytes) throw new IOException("Save too large");
            MessageDigest digest;
            try {
                digest = MessageDigest.getInstance("SHA-256");
            } catch (NoSuchAlgorithmException impossible) {
                throw new IOException(impossible);
            }
            long count = 0;
            try (OpenFile in = source.open(entry.id);
                 OutputStream out = Files.newOutputStream(file.toPath(), StandardOpenOption.CREATE_NEW)) {
                if (in == null) throw new IOException("Cannot open document");
                if (in.length >= 0 && entry.size >= 0 && in.length != entry.size) {
                    throw new IOException("Document length changed");
                }
                long expected = in.length >= 0 ? in.length : entry.size;
                if (expected > remainingBytes) throw new IOException("Save too large");
                reading = in;
                check();
                for (int n; (n = in.read(buffer)) != -1;) {
                    check();
                    if (n <= 0 || n > remainingBytes || (expected >= 0 && n > expected - count)) {
                        throw new IOException("Unexpected save size");
                    }
                    count += n;
                    remainingBytes -= n;
                    out.write(buffer, 0, n);
                    digest.update(buffer, 0, n);
                }
                if (expected >= 0 && expected != count) throw new IOException("Incomplete document");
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
            if (!MessageDigest.isEqual(received, digest.digest())) throw new IOException("Incomplete save copy");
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

    /** Copy the private snapshot to a new folder. Read every file back through the provider
     * and check the final tree. Nothing in the picked tree is ever deleted, on failure or on
     * success: the provider offers no way to prove a document still holds only what this
     * attempt wrote, so the target has no delete at all. INCOMPLETE.txt, written first, says
     * the folder is not a usable copy unless COMPLETE.txt is beside it; COMPLETE.txt is written
     * only once every file read back as copied (#4495 round 9). */
    static final class SaveExport {
        interface Target {
            String root() throws IOException;
            Map<String, Entry> children(String parent) throws IOException;
            String create(String parent, String name, boolean folder) throws IOException;
            String name(String id) throws IOException;
            OutputStream write(String id) throws IOException;
            InputStream read(String id) throws IOException;
        }

        static final String INCOMPLETE_NOTE =
                "This save export is not finished unless a file named COMPLETE.txt is in this"
                + " folder too. Without COMPLETE.txt, do not rely on it.\n";
        static final String COMPLETE_NOTE =
                "Nakagawa copied every file of this save export and read each one back before"
                + " it wrote this note.\n";

        static final class Entry {
            final String name;
            final boolean folder;
            final long size, modified;

            Entry(String name, boolean folder, long size, long modified) {
                this.name = name;
                this.folder = folder;
                this.size = size;
                this.modified = modified;
            }
        }

        private static final class Made {
            final String parent, id, name, path;
            final boolean folder;
            long size;
            byte[] hash;
            Entry checked;

            Made(String parent, String id, String name, String path, boolean folder) {
                this.parent = parent;
                this.id = id;
                this.name = name;
                this.path = path;
                this.folder = folder;
            }

            boolean matches(Entry entry) {
                return entry != null && folder == entry.folder && name.equals(entry.name);
            }
        }

        private final byte[] buffer = new byte[65536];
        private final List<Made> made = new ArrayList<>();
        private final Set<String> ids = new HashSet<>();
        private volatile boolean cancelled;
        private String result;
        private String item = "";
        private boolean committing;
        private Made marker;

        synchronized String poll() {
            return result;
        }

        synchronized void finish(String answer) {
            result = answer;
        }

        /** A running worker checks between provider calls. Cleanup may itself be refused. */
        synchronized void cancel() {
            cancelled = true;
        }

        /** Once the commit has begun a cancel no longer stops the worker: it finishes the note
         * and its check, and the result says what they found. */
        private void check() throws IOException {
            if (cancelled && !committing) throw new IOException("Export closed");
        }

        private synchronized void beginCommit() throws IOException {
            check();
            committing = true;
        }

        private static final class Unconfirmed extends IOException {
            Unconfirmed() { super("The final export state could not be confirmed"); }
        }

        private static String field(String text) {
            if (text == null || !StandardCharsets.UTF_8.newEncoder().canEncode(text)
                    || text.getBytes(StandardCharsets.UTF_8).length >= 256) return "";
            for (int i = 0; i < text.length(); i++) {
                if (text.charAt(i) < 32 || text.charAt(i) == 127) return "";
            }
            return text;
        }

        void run(File snapshot, Target target, String name) {
            String where = "";
            try {
                check();
                String parent = target.root();
                ids.add(parent);
                Map<String, Entry> before = target.children(parent);
                for (Entry entry : before.values()) {
                    if (name.equalsIgnoreCase(entry.name)) {
                        finish("taken\t" + name);
                        return;
                    }
                }
                check();
                String id = target.create(parent, name, true);
                where = target.name(id);
                Made root = remember(target, before, parent, id, name, where, "", true);
                if (root == null) {
                    finish("notnew\t" + named(where));
                    return;
                }
                // Mark the folder before putting save data in it, including if Android stops
                // the process or the provider stops responding before cleanup can run.
                marker = create(target, root, "INCOMPLETE.txt", false);
                try (OutputStream out = target.write(marker.id)) {
                    out.write(INCOMPLETE_NOTE.getBytes(StandardCharsets.UTF_8));
                }
                copyFolder(target, root, snapshot);
                int files = verify(target);
                checkTree(target);
                beginCommit();
                // No rollback from here, even if a reply is lost after the note was made,
                // confirmation fails, or the activity stops waiting for the result. The
                // positive note is a new document of its own, and INCOMPLETE.txt, which another
                // writer may have changed since, is left as it is (#4495 round 9).
                Made complete = create(target, root, "COMPLETE.txt", false);
                writeBytes(target, complete, COMPLETE_NOTE.getBytes(StandardCharsets.UTF_8));
                verifyOne(target, complete);
                checkTree(target);
                // A private receipt beside the snapshot, so a start after an abrupt stop can
                // tell a committed copy from an interrupted one. Best effort: no receipt only
                // means the next start says the copy may have been interrupted.
                try {
                    Files.write(new File(snapshot.getParentFile(), snapshot.getName() + ".committed").toPath(),
                            new byte[0]);
                } catch (IOException | RuntimeException ignored) {
                    // The copy itself is confirmed; only the receipt is missing.
                }
                finish("done\t" + files + "\t" + where);
            } catch (IOException | RuntimeException e) {
                if (committing || e instanceof Unconfirmed || marker == null) {
                    finish("unknown");
                    return;
                }
                // Nothing is deleted after a failure. Another app can replace or edit a file this
                // attempt wrote, keeping its name and document ID, between our last check and a
                // delete, so no listing or read-back can make a delete safe. The INCOMPLETE marker
                // and the failure message tell the player the folder is not a usable copy.
                String incomplete = incompleteFolder(target);
                finish(incomplete.isEmpty() ? "unknown" : "failed\t" + field(item) + "\t" + incomplete);
            }
        }

        private static String named(String name) {
            String exact = field(name);
            return exact.isEmpty() ? "unnamed" : "name:" + exact;
        }

        private Made remember(Target target, Map<String, Entry> before, String parent, String id,
                              String name, String shown, String path, boolean folder) throws IOException {
            if (before.containsKey(id) || ids.contains(id) || !name.equals(shown)) return null;
            Made entry = new Made(parent, id, name, path, folder);
            Entry listed = target.children(parent).get(id);
            if (!entry.matches(listed) || (folder ? !target.children(id).isEmpty() : listed.size != 0)) {
                return null;
            }
            ids.add(id);
            made.add(entry);
            return entry;
        }

        private Made create(Target target, Made parent, String name, boolean folder) throws IOException {
            check();
            String path = parent.path.isEmpty() ? name : parent.path + "/" + name;
            item = path;
            Map<String, Entry> before = target.children(parent.id);
            for (Entry entry : before.values()) {
                if (name.equalsIgnoreCase(entry.name)) throw new IOException("Name already exists");
            }
            String id = target.create(parent.id, name, folder);
            Made entry = remember(target, before, parent.id, id, name, target.name(id), path, folder);
            if (entry == null) throw new IOException("Provider did not create a new document");
            return entry;
        }

        private void copyFolder(Target target, Made parent, File folder) throws IOException {
            File[] children = folder.listFiles();
            if (children == null) throw new IOException("Unreadable snapshot");
            Arrays.sort(children);
            for (File child : children) {
                if (Files.isSymbolicLink(child.toPath())) throw new IOException("Link in snapshot");
                if (child.isDirectory()) copyFolder(target, create(target, parent, child.getName(), true), child);
                else if (child.isFile()) copyFile(target, create(target, parent, child.getName(), false), child);
                else throw new IOException("Not a regular file");
            }
        }

        private static MessageDigest digest() throws IOException {
            try {
                return MessageDigest.getInstance("SHA-256");
            } catch (NoSuchAlgorithmException impossible) {
                throw new IOException(impossible);
            }
        }

        private void copyFile(Target target, Made entry, File file) throws IOException {
            MessageDigest digest = digest();
            long size = file.length();
            long written = 0;
            try (InputStream in = Files.newInputStream(file.toPath());
                 OutputStream out = target.write(entry.id)) {
                for (int n; (n = in.read(buffer)) != -1;) {
                    check();
                    out.write(buffer, 0, n);
                    digest.update(buffer, 0, n);
                    written += n;
                }
            }
            if (written != size) throw new IOException("Snapshot changed");
            entry.size = written;
            entry.hash = digest.digest();
        }

        /** Writes bytes to a new file of this attempt and keeps what verifyOne checks. */
        private void writeBytes(Target target, Made entry, byte[] bytes) throws IOException {
            try (OutputStream out = target.write(entry.id)) {
                out.write(bytes);
            }
            entry.size = bytes.length;
            entry.hash = digest().digest(bytes);
        }

        private int verify(Target target) throws IOException {
            int files = 0;
            for (Made entry : made) {
                if (entry.folder || entry == marker) continue;
                verifyOne(target, entry);
                files++;
            }
            return files;
        }

        /** Reads one written file back: same bytes, and the same size and time before and after. */
        private void verifyOne(Target target, Made entry) throws IOException {
            check();
            item = entry.path;
            Entry before = target.children(entry.parent).get(entry.id);
            if (!entry.matches(before) || before.size != entry.size) throw new Unconfirmed();
            MessageDigest digest = digest();
            long read = 0;
            try (InputStream back = target.read(entry.id)) {
                for (int n; (n = back.read(buffer)) != -1;) {
                    check();
                    if (n <= 0 || n > entry.size - read) throw new IOException("Wrong file size");
                    digest.update(buffer, 0, n);
                    read += n;
                }
            }
            if (read != entry.size || !MessageDigest.isEqual(entry.hash, digest.digest())) {
                throw new IOException("The copy reads back differently");
            }
            Entry after = target.children(entry.parent).get(entry.id);
            if (!entry.matches(after) || !sameMetadata(before, after)) throw new Unconfirmed();
            entry.checked = after;
        }

        private static boolean sameMetadata(Entry a, Entry b) {
            return a.size == b.size && a.modified == b.modified;
        }

        /** Every document this attempt made is where it was made, with its name and kind, each
         * file read back is unchanged, and no folder holds anything else. */
        private void checkTree(Target target) throws IOException {
            try {
                Map<String, Integer> expected = new HashMap<>();
                Map<String, Map<String, Entry>> listings = new HashMap<>();
                for (Made entry : made) {
                    expected.merge(entry.parent, 1, Integer::sum);
                    if (entry.folder) expected.putIfAbsent(entry.id, 0);
                }
                for (Made entry : made) {
                    Map<String, Entry> siblings = listings.get(entry.parent);
                    if (siblings == null) {
                        siblings = target.children(entry.parent);
                        listings.put(entry.parent, siblings);
                    }
                    Entry listed = siblings.get(entry.id);
                    if (!entry.matches(listed) || (entry.checked != null && !sameMetadata(entry.checked, listed))) {
                        throw new Unconfirmed();
                    }
                    if (entry.folder) {
                        Map<String, Entry> children = target.children(entry.id);
                        if (children.size() != expected.get(entry.id)) throw new Unconfirmed();
                        listings.put(entry.id, children);
                    }
                }
            } catch (IOException | RuntimeException unavailable) {
                throw new Unconfirmed();
            }
        }

        private String incompleteFolder(Target target) {
            Made root = made.get(0);
            try {
                Entry shown = target.children(root.parent).get(root.id);
                return shown != null && shown.folder && marker.matches(target.children(root.id).get(marker.id))
                        ? field(shown.name) : "";
            } catch (IOException | RuntimeException unavailable) {
                return "";
            }
        }
    }

    /** SaveExport's target: the picked tree through the Storage Access Framework, under the
     * transient read and write grant the picker gave. */
    private static final class ExportDocuments implements SaveExport.Target {
        private final ContentResolver resolver;
        private final Uri tree;
        private static final String[] NAME = { Document.COLUMN_DISPLAY_NAME };

        ExportDocuments(ContentResolver resolver, Uri tree) {
            this.resolver = resolver;
            this.tree = tree;
        }

        @Override
        public String root() {
            return DocumentsContract.buildDocumentUriUsingTree(tree,
                    DocumentsContract.getTreeDocumentId(tree)).toString();
        }

        @Override
        public Map<String, SaveExport.Entry> children(String parent) throws IOException {
            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree,
                    DocumentsContract.getDocumentId(Uri.parse(parent)));
            String[] columns = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
                    Document.COLUMN_MIME_TYPE, Document.COLUMN_FLAGS, Document.COLUMN_SIZE,
                    Document.COLUMN_LAST_MODIFIED };
            Map<String, SaveExport.Entry> entries = new HashMap<>();
            try (Cursor cursor = resolver.query(children, columns, null, null, null)) {
                if (cursor == null) throw new IOException("No document listing");
                SaveDocuments.complete(cursor);
                while (cursor.moveToNext()) {
                    SaveTree.Entry entry = SaveDocuments.entry(cursor);
                    String id = DocumentsContract.buildDocumentUriUsingTree(tree, entry.id).toString();
                    int column = cursor.getColumnIndex(Document.COLUMN_LAST_MODIFIED);
                    long modified = column < 0 || cursor.isNull(column) ? -1 : cursor.getLong(column);
                    if (entry.name == null || entries.put(id,
                            new SaveExport.Entry(entry.name, entry.directory, entry.size, modified)) != null) {
                        throw new IOException("Ambiguous document listing");
                    }
                }
                SaveDocuments.complete(cursor);
            }
            return entries;
        }

        @Override
        public String create(String parent, String name, boolean folder) throws IOException {
            Uri made = DocumentsContract.createDocument(resolver, Uri.parse(parent),
                    folder ? Document.MIME_TYPE_DIR : "application/octet-stream", name);
            if (made == null) throw new IOException("Cannot create document");
            if (!tree.getAuthority().equals(made.getAuthority())) throw new IOException("Wrong provider");
            return DocumentsContract.buildDocumentUriUsingTree(tree,
                    DocumentsContract.getDocumentId(made)).toString();
        }

        @Override
        public String name(String id) throws IOException {
            try (Cursor cursor = resolver.query(Uri.parse(id), NAME, null, null, null)) {
                if (cursor == null || cursor.getCount() != 1 || !cursor.moveToFirst()) {
                    throw new IOException("No document");
                }
                SaveDocuments.complete(cursor);
                return cursor.getString(0);
            }
        }

        @Override
        public OutputStream write(String id) throws IOException {
            OutputStream out = resolver.openOutputStream(Uri.parse(id), "w");
            if (out == null) throw new IOException("Cannot write document");
            return out;
        }

        @Override
        public InputStream read(String id) throws IOException {
            InputStream in = resolver.openInputStream(Uri.parse(id));
            if (in == null) throw new IOException("Cannot read document");
            return in;
        }
    }

    private static final class SaveDocuments implements SaveTree.Source {
        private final ContentResolver resolver;
        private final Uri tree;
        private final CancellationSignal signal;
        private static final String[] COLUMNS = {
            Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_SIZE, Document.COLUMN_FLAGS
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
                throw new IOException("Document is not complete");
            }
            if (id == null || id.isEmpty() || mime == null || mime.isEmpty()) {
                throw new IOException("Missing document metadata");
            }
            int column = cursor.getColumnIndex(Document.COLUMN_SIZE);
            long size = column < 0 || cursor.isNull(column) ? -1 : cursor.getLong(column);
            return new SaveTree.Entry(id, name, Document.MIME_TYPE_DIR.equals(mime), size);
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
            String id = DocumentsContract.getTreeDocumentId(tree);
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
        public SaveTree.OpenFile open(String id) throws IOException {
            AssetFileDescriptor file = resolver.openAssetFileDescriptor(document(id), "r", signal);
            if (file == null) throw new IOException("Cannot open document");
            try {
                long length = file.getLength();
                return new SaveTree.OpenFile(file.createInputStream(), length); // owns the descriptor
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
    private static final ExecutorService sExportCopies = saveWorkers();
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
                    Log.w(NakagawaHost.TAG, "Save providers are still cancelling");
                }
            }
        }
    }

    private static final class ExportRequest {
        final long id;
        final int code = sSaveCode.getAndUpdate(i -> i == 0x7fff ? 0x7000 : i + 1);
        final SaveExport copy = new SaveExport();
        final File snapshot;
        final String name;
        boolean awaitingResult;
        boolean copying;

        ExportRequest(long id, String snapshot, String name) {
            this.id = id;
            this.snapshot = new File(snapshot);
            this.name = name;
        }
    }

    private final Object mSaveLock = new Object();
    private SaveRequest mSave;
    private ExportRequest mExport;
    private File mSaveInbox;

    private void startExportPicker(ExportRequest request) {
        synchronized (mSaveLock) {
            if (mExport != request) return;
            if (sCurrent != this || isFinishing() || isDestroyed()) {
                request.copy.finish("cancelled");
                return;
            }
            try {
                Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
                pick.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                        | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
                pick.putExtra(Intent.EXTRA_LOCAL_ONLY, true);
                request.awaitingResult = true;
                startActivityForResult(pick, request.code);
            } catch (RuntimeException failure) {
                request.awaitingResult = false;
                request.copy.finish("unavailable");
            }
        }
    }

    /** Called by player_host_save_export on SDL's thread (#4495). The reply includes the phase. The
     * snapshot is the native side's, which removes it after the answer or RELEASE. */
    private byte[] saveExport(long id, int action, String snapshot, String name) {
        String answer = saveExportReply(id, action, snapshot, name);
        return answer == null ? null : answer.getBytes(StandardCharsets.UTF_8);
    }

    private String saveExportReply(long id, int action, String snapshot, String name) {
        synchronized (mSaveLock) {
            if (action == 1) {
                if (mExport != null || sCurrent != this || snapshot == null || name == null) {
                    return "unavailable";
                }
                ExportRequest request = new ExportRequest(id, snapshot, name);
                mExport = request;
                runOnUiThread(() -> startExportPicker(request));
            }
            if (mExport == null || mExport.id != id) return "unknown";
            if (action == 2) {
                mExport.copy.cancel();
                mExport = null;
                return "cancelled";
            }
            if (sCurrent != this) return "unknown";
            String answer = mExport.copy.poll();
            return answer != null ? answer : mExport.copying ? "copying" : "picking";
        }
    }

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

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        synchronized (mSaveLock) {
            ExportRequest export = mExport;
            if (export != null && export.awaitingResult && requestCode == export.code) {
                export.awaitingResult = false;
                if (resultCode == RESULT_CANCELED) {
                    export.copy.finish("cancelled");
                } else if (sCurrent != this || resultCode != RESULT_OK || data == null
                        || data.getData() == null) {
                    export.copy.finish("unknown");
                } else {
                    export.copying = true;
                    ExportDocuments documents = new ExportDocuments(
                            getApplicationContext().getContentResolver(), data.getData());
                    try {
                        sExportCopies.execute(() -> export.copy.run(export.snapshot, documents,
                                                                  export.name));
                    } catch (RejectedExecutionException busy) {
                        export.copy.finish("unknown");
                    }
                }
                return;
            }
            SaveRequest request = mSave;
            if (request != null && request.awaitingResult && requestCode == request.code) {
                request.awaitingResult = false;
                if (resultCode == RESULT_CANCELED || sCurrent != this) {
                    request.copy.failed("cancelled");
                } else if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                    request.copy.failed("unreadable");
                } else {
                    SaveDocuments documents = new SaveDocuments(getApplicationContext().getContentResolver(),
                            data.getData(), request.signal);
                    File inbox = mSaveInbox;
                    try {
                        sSaveCopies.execute(() -> request.copy.prepare(documents, inbox));
                        request.copying = true;
                    } catch (RejectedExecutionException busy) {
                        request.copy.failed("unreadable");
                    }
                }
                return;
            }
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    private UnpackPanel mUnpackPanel;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        sCurrent = this;
        synchronized (sWaitLock) {
            sClosing = false;
        }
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
        File packageInbox = getExternalFilesDir("package-import");
        NakagawaHost.setenv("NK_ANDROID_PACKAGE_INBOX",
                packageInbox == null ? "" : packageInbox.getAbsolutePath());
        super.onCreate(savedInstanceState);
        String unpackFailure = NakagawaHost.bundledFilesError();
        if (unpackFailure != null && !mBrokenLibraries) showBundledFilesFailure(unpackFailure);
        if (!mBrokenLibraries) NakagawaHost.sendBackToSdl(this);
        // Before onResume, where SDL starts its thread and so main().
        ToolchainArchive.Install install = NakagawaHost.startToolchain(this);
        sToolchain = install;
        if (install != null && mLayout != null) mUnpackPanel = new UnpackPanel(this, install);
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

    @Override
    protected void onDestroy() {
        if (sCurrent == this) sCurrent = null;
        synchronized (mSaveLock) {
            if (mExport != null) mExport.copy.cancel();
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
            // The worker stops at its next check; an uncommitted copy stays marked INCOMPLETE.
            if (mExport != null) mExport.copy.cancel();
            mExport = null;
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
        super.main();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (mUnpackPanel != null && mUnpackPanel.key(event)) return true;
        return super.dispatchKeyEvent(event);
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

    /**
     * Starts one title's runtime in the ":title" process (TitleActivity). Called from native code
     * (nk_platform_spawn_process) with what a desktop launch passes to its child: the runtime's
     * library path in place of the executable, the arguments after argv[0], KEY=VALUE environment
     * entries, the working directory and the run-log path (either may be null).
     */
    public static boolean startTitle(String library, String[] args, String[] env, String cwd,
                                     String logPath) {
        LauncherActivity launcher = sCurrent;
        if (launcher == null) return false;
        Intent intent = new Intent(launcher, TitleActivity.class);
        intent.putExtra(TitleActivity.EXTRA_LIBRARY, library);
        intent.putExtra(TitleActivity.EXTRA_ARGS, args);
        intent.putExtra(TitleActivity.EXTRA_ENV, env);
        if (cwd != null) intent.putExtra(TitleActivity.EXTRA_CWD, cwd);
        if (logPath != null) intent.putExtra(TitleActivity.EXTRA_LOG, logPath);
        Log.i(NakagawaHost.TAG, "TITLE_START library=" + library + " args=" + args.length);
        launcher.runOnUiThread(() -> launcher.startActivity(intent));
        return true;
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
