package org.capcomp.webprobe;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;

public final class Probe extends Activity {
    private static final String TAG = "WebProbe";
    private static final String HTTPS = "https://example.org/";

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        WebView web = new WebView(this);
        setContentView(web);
        web.getSettings().setJavaScriptEnabled(true);
        web.setWebViewClient(new WebViewClient() {
            @Override
            public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
                Log.e(TAG, request.getUrl() + " " + error.getDescription());
            }

            @Override
            public void onPageFinished(WebView view, String url) {
                Log.i(TAG, "finished " + url);
                boolean local = "about:blank".equals(url);
                String check = local
                    ? "document.getElementById('result').textContent === '42'"
                    : "location.origin === 'https://example.org' && document.title === 'Example Domain'";
                view.evaluateJavascript(check + " && document.body.offsetHeight > 0", value -> {
                    if (!"true".equals(value)) {
                        Log.e(TAG, "DOM check failed for " + url);
                        return;
                    }
                    view.postVisualStateCallback(1, new WebView.VisualStateCallback() {
                        @Override
                        public void onComplete(long id) {
                            Log.i(TAG, "PASS " + url + " " + view.getWidth() + "x" + view.getHeight());
                            if (local) {
                                view.loadUrl(HTTPS);
                            }
                        }
                    });
                });
            }
        });
        web.loadDataWithBaseURL(null, "<h1>WebView</h1><p id='result'></p>"
            + "<script>document.getElementById('result').textContent = 6 * 7;</script>",
            "text/html", "UTF-8", null);
    }
}
