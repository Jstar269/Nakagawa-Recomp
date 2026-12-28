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
import android.net.Uri;
import android.graphics.Color;
import android.os.Build;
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
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HashMap;
import java.util.HashSet;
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
            Log.w(NakagawaHost.TAG, "Optional document metadata is unavailable: "
                    + NakagawaHost.reason(failure));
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

        /** A check that refused the save, by the word the player's card goes by
         * (player_app_save_copy_failed in src/player/player_state.c). Any other failure is "read". */
        static final class Refused extends IOException {
            final String check;

            Refused(String check, String message) {
                super(message);
                this.check = check;
            }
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
                seen.add(root.id);
                try {
                    Files.createDirectories(inbox.toPath());
                    work = Files.createTempDirectory(inbox.toPath(), "pick-").toFile();
                } catch (IOException e) {
                    throw storage(e);
                }
                File save = new File(work, root.name);
                copyDirectory(source, root, save, 1);
                if (!new File(save, "PARAM.SFO").isFile()) {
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

        private void copyFile(Source source, Entry entry, File file) throws IOException {
            if (entry.size > remainingBytes) throw new Refused("too-large", "Save too large");
            MessageDigest digest;
            try {
                digest = MessageDigest.getInstance("SHA-256");
            } catch (NoSuchAlgorithmException impossible) {
                throw new IOException(impossible);
            }
            long count = 0;
            try (OpenFile in = source.open(entry.id);
                 OutputStream out = create(file)) {
                if (in == null) throw new IOException("Cannot open document");
                if (in.length >= 0 && entry.size >= 0 && in.length != entry.size) {
                    throw new Refused("changed", "Document length changed");
                }
                long expected = in.length >= 0 ? in.length : entry.size;
                if (expected > remainingBytes) throw new Refused("too-large", "Save too large");
                reading = in;
                check();
                for (int n; (n = in.read(buffer)) != -1;) {
                    check();
                    if (n > remainingBytes) throw new Refused("too-large", "Save too large");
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

    private static final class SaveDocuments implements SaveTree.Source {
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

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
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
     * moves or ends: BuildService keeps it going with the screen off. A build's start, not its
     * later steps, asks for notifications, for the service's progress; the build runs whatever
     * the answer.
     */
    private void buildState(boolean running, byte[] title, int percent, int process) {
        String name = new String(title, StandardCharsets.UTF_8);
        runOnUiThread(() -> {
            boolean starts = buildStarts(mBuildRunning, running);
            mBuildRunning = running;
            if (starts && sCurrent == this) ask(NOTIFICATIONS);
            BuildService.update(getApplicationContext(), running, name, percent, process);
        });
    }

    /** Called by player_host_ask_local_network on SDL's thread when Local play is turned on. */
    private void askLocalNetwork() {
        runOnUiThread(() -> ask(LOCAL_NETWORK));
    }

    /** Called by player_host_local_network_allowed on SDL's thread. */
    private boolean localNetworkAllowed() {
        return allowed(LOCAL_NETWORK);
    }

    private UnpackPanel mUnpackPanel;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        sCurrent = this;
        synchronized (sWaitLock) {
            sClosing = false;
        }
        NakagawaHost.holdHandheldLandscape(this);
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
        NakagawaHost.setenv("NK_ANDROID_VULKAN_1_1", NakagawaHost.vulkanAnswer(this));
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
        super.main();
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
     * entries, the working directory and the run-log path (either may be null).
     */
    public static boolean startTitle(String library, String[] args, String[] env, String cwd,
                                     String logPath) {
        LauncherActivity launcher = sCurrent;
        if (launcher == null) return false;
        Intent intent = new Intent(launcher,
                TitleActivity.entry(NakagawaHost.deviceLandscape(launcher)));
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
