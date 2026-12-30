package dcl.secondscreen;

import android.os.Handler;
import android.util.Pair;
import android.view.InputWindowHandle;
import android.window.WindowInfosListener;

/** Watches whether an app has a window on one display. */
final class AppWindows extends WindowInfosListener {
    interface Listener {
        void shown(boolean any);
    }

    // android.os.InputConfig and WindowManager.LayoutParams
    private static final int NOT_VISIBLE = 1 << 1;
    private static final int LAST_APPLICATION_WINDOW = 99;
    private static final int TYPE_PRESENTATION = 2037;

    private final int display;
    private final Handler handler;
    private final Listener listener;
    private Boolean last;

    AppWindows(int display, Handler handler, Listener listener) {
        this.display = display;
        this.handler = handler;
        this.listener = listener;
    }

    void start() {
        Pair<InputWindowHandle[], DisplayInfo[]> now = register();
        synchronized (this) {
            // Anything reported since is newer.
            if (last == null) onWindowInfosChanged(now.first, now.second);
        }
    }

    // Also called on a binder thread.
    @Override
    public synchronized void onWindowInfosChanged(InputWindowHandle[] windows, DisplayInfo[] displays) {
        boolean any = false;
        for (InputWindowHandle window : windows) {
            if (window == null || window.displayId != display || (window.inputConfig & NOT_VISIBLE) != 0) continue;
            int type = window.layoutParamsType;
            any |= type > 0 && type <= LAST_APPLICATION_WINDOW || type == TYPE_PRESENTATION;
        }
        if (last != null && last == any) return;
        last = any;
        final boolean shown = any;
        handler.post(new Runnable() {
            @Override
            public void run() {
                listener.shown(shown);
            }
        });
    }
}
