package android.window;

import android.util.Pair;
import android.view.InputWindowHandle;

// Compiled against only; Android 14 has the real one.
public abstract class WindowInfosListener {
    public abstract void onWindowInfosChanged(InputWindowHandle[] windowHandles, DisplayInfo[] displayInfos);

    public Pair<InputWindowHandle[], DisplayInfo[]> register() {
        throw new UnsupportedOperationException();
    }

    public static final class DisplayInfo {
    }
}
