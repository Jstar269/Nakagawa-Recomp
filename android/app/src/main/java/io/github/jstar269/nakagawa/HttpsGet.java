// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

package io.github.jstar269.nakagawa;

import java.io.IOException;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.Future;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.TimeoutException;

/**
 * One HTTPS GET for the player's opt-in features (#5102): the update check and download, and the
 * features that share their transport. The native side (nk_platform_android_https_get in
 * src/core/nk_platform_posix.c) uses it from the request's own thread, and the redirect rule, the
 * allowed hosts and the size limits stay in http_open_hops (src/player/package_builder.c), as on
 * Windows: this class follows no redirect and sends nothing but the request line, the user agent
 * it is given and the system client's own headers.
 *
 * <p>HttpURLConnection blocks, for up to its timeouts, in the connect, in the wait for the answer
 * and in each read. So those calls run on a thread of this request's own, and the caller waits for
 * them in short steps ({@link #answered}, {@link #read}). A caller that gives up calls
 * {@link #close} and is gone at once, wherever the network holds the request (#5211).
 *
 * <p>Plain Java with no Android classes, so tools/test_android_build.py runs it on the host.
 */
final class HttpsGet {
    /** As WinHTTP's (WinHttpSetTimeouts in package_builder.c): 15 s to connect, 30 s per read. */
    static final int CONNECT_TIMEOUT_MS = 15000;
    static final int READ_TIMEOUT_MS = 30000;
    /** {@link #status} while no answer arrived. */
    static final int NO_ANSWER = -1;
    /** {@link #read}: the bytes are still on their way. */
    static final int WAITING = -2;

    /** How a connection is opened; the host test gives its own. */
    interface Opener {
        HttpURLConnection open(URL url) throws IOException;
    }

    private static final Opener SYSTEM = url -> (HttpURLConnection) url.openConnection();

    /* What the answer said, for the caller once answered() is true. */
    int status = NO_ANSWER;
    /** The Location header, or null. */
    String location;
    /** The Content-Type header, or null. */
    String contentType;
    /** The Content-Length, or -1 when the answer has none. */
    long contentLength = -1;

    private final ExecutorService mNetwork = Executors.newSingleThreadExecutor(task -> {
        Thread thread = new Thread(task, "nakagawa-https");
        thread.setDaemon(true);
        return thread;
    });
    private final Future<?> mAnswer;
    /** The read in progress, or null. */
    private Future<Integer> mRead;
    private volatile boolean mClosed;
    private volatile HttpURLConnection mConnection;
    private InputStream mBody;   // the network thread's

    private HttpsGet(URL target, String userAgent, Opener opener) {
        mAnswer = mNetwork.submit(() -> send(target, userAgent, opener));
    }

    /** Starts the GET and returns at once; null when it is not one to send. */
    static HttpsGet open(String url, String userAgent) {
        return open(url, userAgent, SYSTEM);
    }

    static HttpsGet open(String url, String userAgent, Opener opener) {
        try {
            URL target = new URL(url);
            // Only HTTPS: the system client would otherwise send a plain request.
            if (!"https".equals(target.getProtocol()) || userAgent == null) return null;
            return new HttpsGet(target, userAgent, opener);
        } catch (IOException | RuntimeException e) {
            return null;
        }
    }

    /** On the network thread: leaves status at NO_ANSWER for no connection, TLS or a timeout. */
    private void send(URL target, String userAgent, Opener opener) {
        try {
            HttpURLConnection connection = opener.open(target);
            mConnection = connection;
            connection.setInstanceFollowRedirects(false);
            connection.setUseCaches(false);
            connection.setConnectTimeout(CONNECT_TIMEOUT_MS);
            connection.setReadTimeout(READ_TIMEOUT_MS);
            connection.setRequestMethod("GET");
            connection.setRequestProperty("User-Agent", userAgent);
            // The bytes as the server stores them: a checksum is taken of exactly those.
            connection.setRequestProperty("Accept-Encoding", "identity");
            if (mClosed) return;   // given up before anything was sent
            int answer = connection.getResponseCode();
            if (answer < 0) return;
            mBody = answer >= 400 ? connection.getErrorStream() : connection.getInputStream();
            location = connection.getHeaderField("Location");
            contentType = connection.getContentType();
            contentLength = connection.getContentLengthLong();
            status = answer;
        } catch (IOException | RuntimeException e) {
            // No answer; close() releases the connection.
        }
    }

    /**
     * Waits up to {@code waitMs} for the answer. True once the request got one or failed, and then
     * {@link #status} says which; false while it is still on its way.
     */
    boolean answered(int waitMs) {
        try {
            mAnswer.get(waitMs, TimeUnit.MILLISECONDS);
        } catch (TimeoutException e) {
            return false;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            status = NO_ANSWER;
        } catch (ExecutionException | RuntimeException e) {
            status = NO_ANSWER;
        }
        return true;
    }

    /**
     * Reads up to {@code length} bytes of the body (at most {@code buffer.length}) into
     * {@code buffer}: the count, 0 at the end of the body, -1 when the read failed, or
     * {@link #WAITING} when nothing came within {@code waitMs}. After WAITING the same read goes
     * on: call again with the same buffer and length.
     */
    int read(byte[] buffer, int length, int waitMs) {
        if (length <= 0 || length > buffer.length) return -1;
        try {
            if (mRead == null) mRead = mNetwork.submit(() -> readBody(buffer, length));
            int count = mRead.get(waitMs, TimeUnit.MILLISECONDS);
            mRead = null;
            return count;
        } catch (TimeoutException e) {
            return WAITING;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return -1;
        } catch (ExecutionException | RuntimeException e) {
            return -1;
        }
    }

    private int readBody(byte[] buffer, int length) throws IOException {
        if (mBody == null) return 0;
        int count = mBody.read(buffer, 0, length);
        return count < 0 ? 0 : count;
    }

    /**
     * Ends the request without waiting for the network. A call still in progress there is told to
     * stop with disconnect(), on a thread of its own: closing a TLS connection can wait for the
     * network too. Should the call stay until its timeout all the same, only these two threads
     * wait, and nobody uses what it brings.
     */
    void close() {
        mClosed = true;
        HttpURLConnection connection = mConnection;
        boolean busy = !mAnswer.isDone() || (mRead != null && !mRead.isDone());
        boolean told = busy && connection != null;
        if (told) {
            Thread stop = new Thread(() -> disconnect(connection), "nakagawa-https-stop");
            stop.setDaemon(true);
            stop.start();
        }
        mNetwork.execute(() -> release(told));
        mNetwork.shutdown();   // the release above still runs
    }

    /** {@code told}: the other thread disconnects, perhaps at this moment. */
    private void release(boolean told) {
        try {
            if (mBody != null) mBody.close();
        } catch (IOException | RuntimeException ignored) {
            // The connection is released below whatever the stream said.
        }
        if (!told && mConnection != null) disconnect(mConnection);
    }

    private static void disconnect(HttpURLConnection connection) {
        try {
            connection.disconnect();
        } catch (RuntimeException ignored) {
            // It is given up either way.
        }
    }
}
