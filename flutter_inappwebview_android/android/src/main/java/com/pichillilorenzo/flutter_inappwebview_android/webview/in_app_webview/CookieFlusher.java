package com.pichillilorenzo.flutter_inappwebview_android.webview.in_app_webview;

import android.util.Log;
import android.webkit.CookieManager;

import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Sync Player patch: flushes WebView cookies to disk off the main thread.
 *
 * Upstream calls {@code CookieManager.getInstance().flush()} on the main thread in every
 * {@code onPageFinished}. That call blocks until Chromium's cookie store finishes writing, and
 * on busy pages it holds the main thread long enough to raise "Input dispatching timed out"
 * ANRs (Play Console cluster "Native method - J.N.VJ", stack
 * {@code CookieManagerAdapter.flush <- InAppWebViewClientCompat.onPageFinished}).
 *
 * CookieManager is thread-safe, so the flush runs on one background thread instead. Requests
 * that arrive while a flush is still queued are coalesced into it.
 */
final class CookieFlusher {
  private static final String LOG_TAG = "CookieFlusher";

  private static final ExecutorService EXECUTOR = Executors.newSingleThreadExecutor(runnable -> {
    Thread thread = new Thread(runnable, "InAppWebView-CookieFlush");
    thread.setDaemon(true);
    return thread;
  });

  private static final AtomicBoolean queued = new AtomicBoolean(false);

  private CookieFlusher() {}

  static void flushAsync() {
    if (!queued.compareAndSet(false, true)) return;
    EXECUTOR.execute(() -> {
      // Cleared before flushing, so a page that finishes during this flush queues another.
      queued.set(false);
      try {
        CookieManager.getInstance().flush();
      } catch (Throwable t) {
        Log.w(LOG_TAG, "Cookie flush failed", t);
      }
    });
  }
}
