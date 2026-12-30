// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import android.content.Intent;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.os.Bundle;
import android.os.CancellationSignal;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;

import java.io.File;
import java.io.FileNotFoundException;

/** The test APK owns the export and the grant. The launcher has neither until the user picks it. */
public final class ExportProvider extends DocumentsProvider {
    static final String AUTHORITY = "io.github.jstar269.nakagawa.test.exports";
    static final String TITLE = "Nakagawa exports";
    private static final String[] DOCUMENT = {Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME,
            Document.COLUMN_MIME_TYPE, Document.COLUMN_FLAGS, Document.COLUMN_SIZE};

    @Override public boolean onCreate() { return true; }

    @Override public Cursor queryRoots(String[] projection) {
        MatrixCursor rows = new MatrixCursor(projection != null ? projection : new String[]{
                Root.COLUMN_ROOT_ID, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_TITLE, Root.COLUMN_FLAGS});
        rows.newRow().add(Root.COLUMN_ROOT_ID, "exports").add(Root.COLUMN_DOCUMENT_ID, "root")
                .add(Root.COLUMN_TITLE, TITLE).add(Root.COLUMN_FLAGS, Root.FLAG_LOCAL_ONLY);
        return rows;
    }

    private File export() {
        return new File(getContext().getFilesDir(), "game.nkandroid");
    }

    private void append(MatrixCursor rows, String id) throws FileNotFoundException {
        boolean root = "root".equals(id);
        if (!root && !"game".equals(id) && !"broken".equals(id)) throw new FileNotFoundException(id);
        rows.newRow().add(Document.COLUMN_DOCUMENT_ID, id)
                .add(Document.COLUMN_DISPLAY_NAME, root ? TITLE : id + ".nkandroid")
                .add(Document.COLUMN_MIME_TYPE, root ? Document.MIME_TYPE_DIR : "application/octet-stream")
                .add(Document.COLUMN_FLAGS, 0).add(Document.COLUMN_SIZE, root ? null : export().length());
    }

    @Override public Cursor queryDocument(String id, String[] projection) throws FileNotFoundException {
        MatrixCursor rows = new MatrixCursor(projection != null ? projection : DOCUMENT);
        append(rows, id);
        return rows;
    }

    @Override public Cursor queryChildDocuments(String parent, String[] projection, String sort)
            throws FileNotFoundException {
        if (!"root".equals(parent)) throw new FileNotFoundException(parent);
        MatrixCursor rows = new MatrixCursor(projection != null ? projection : DOCUMENT);
        append(rows, "game");
        append(rows, "broken");
        return rows;
    }

    @Override public ParcelFileDescriptor openDocument(String id, String mode, CancellationSignal signal)
            throws FileNotFoundException {
        if (!"r".equals(mode)) throw new FileNotFoundException(mode);
        android.util.Log.i("nakagawa", "EXPORT_OPEN " + id);
        if (!"game".equals(id)) throw new FileNotFoundException(id);
        return ParcelFileDescriptor.open(export(), ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override public Bundle call(String method, String arg, Bundle extras) {
        if (!"revoke".equals(method)) return super.call(method, arg, extras);
        getContext().revokeUriPermission(DocumentsContract.buildDocumentUri(AUTHORITY, "game"),
                Intent.FLAG_GRANT_READ_URI_PERMISSION);
        return Bundle.EMPTY;
    }
}
