// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;

/**
 * One HTTPS GET for the player's opt-in features (#5102): the update check and download, and the
 * features that share their transport. The native side (nk_platform_android_https_get in
 * src/core/nk_platform_posix.c) calls it on the request's own thread, and the redirect rule, the
 * allowed hosts and the size limits stay in package_http_open_following
 * (src/player/package_builder.c), as on Windows: this class follows no redirect and sends nothing
 * but the request line, the user agent it is given and the system client's own headers.
 *
 * <p>Plain Java with no Android classes, so tools/test_android_build.py runs it on the host.
 */
final class HttpsGet {
    /** As WinHTTP's (WinHttpSetTimeouts in package_builder.c): 15 s to connect, 30 s per read. */
    static final int CONNECT_TIMEOUT_MS = 15000;
    static final int READ_TIMEOUT_MS = 30000;

    /** How a connection is opened; the host test gives its own. */
    interface Opener {
        HttpURLConnection open(URL url) throws IOException;
    }

    private static final Opener SYSTEM = url -> (HttpURLConnection) url.openConnection();

    final int status;
    /** The Location header, or null. */
    final String location;
    /** The Content-Length, or -1 when the answer has none. */
    final long contentLength;
    private final HttpURLConnection mConnection;
    private final InputStream mBody;

    private HttpsGet(HttpURLConnection connection, int status, String location, long length,
                     InputStream body) {
        mConnection = connection;
        this.status = status;
        this.location = location;
        this.contentLength = length;
        mBody = body;
    }

    /** Sends the GET; null when no answer arrived (no connection, TLS, a timeout). */
    static HttpsGet open(String url, String userAgent) {
        return open(url, userAgent, SYSTEM);
    }

    static HttpsGet open(String url, String userAgent, Opener opener) {
        HttpURLConnection connection = null;
        try {
            URL target = new URL(url);
            // Only HTTPS: the system client would otherwise send a plain request.
            if (!"https".equals(target.getProtocol()) || userAgent == null) return null;
            connection = opener.open(target);
            connection.setInstanceFollowRedirects(false);
            connection.setUseCaches(false);
            connection.setConnectTimeout(CONNECT_TIMEOUT_MS);
            connection.setReadTimeout(READ_TIMEOUT_MS);
            connection.setRequestMethod("GET");
            connection.setRequestProperty("User-Agent", userAgent);
            // The bytes as the server stores them: a checksum is taken of exactly those.
            connection.setRequestProperty("Accept-Encoding", "identity");
            int status = connection.getResponseCode();
            if (status < 0) {
                connection.disconnect();
                return null;
            }
            InputStream body = status >= 400 ? connection.getErrorStream()
                    : connection.getInputStream();
            return new HttpsGet(connection, status, connection.getHeaderField("Location"),
                    connection.getContentLengthLong(), body);
        } catch (IOException | RuntimeException e) {
            if (connection != null) connection.disconnect();
            return null;
        }
    }

    /**
     * Reads up to {@code length} bytes of the body (at most {@code buffer.length}) into
     * {@code buffer}: the count, 0 at the end of the body, or -1 when the read failed.
     */
    int read(byte[] buffer, int length) {
        if (length <= 0 || length > buffer.length) return -1;
        if (mBody == null) return 0;
        try {
            int n = mBody.read(buffer, 0, length);
            return n < 0 ? 0 : n;
        } catch (IOException | RuntimeException e) {
            return -1;
        }
    }

    void close() {
        try {
            if (mBody != null) mBody.close();
        } catch (IOException ignored) {
            // The connection is released below whatever the stream said.
        }
        mConnection.disconnect();
    }
}
