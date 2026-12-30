package dcl.secondscreen;

import android.content.Context;
import android.graphics.PixelFormat;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.MotionEvent;

import java.io.File;
import java.io.FileDescriptor;
import java.io.FileWriter;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Date;

/**
 * Gives Android a second screen on a second Wayland compositor. Android's display HAL in Lepton 14 only
 * knows one screen, so this makes a virtual display that apps can present on, puts its frames in a
 * window on the other compositor and sends that window's touches back.
 *
 * Runs in the container as Android's system user, from an init service:
 * app_process Main SOCKET DPI LOG [copy]
 */
public final class Main implements Panel.Listener, TouchStream.Sink, AppWindows.Listener {
    static final String TAG = "DclSecondScreen";
    static final String DISPLAY_NAME = "Second screen";
    /** Tells the app's launch that the display is there, or that there won't be one. */
    private static final String STATE = "dcl.second_screen";

    // DisplayManager.VIRTUAL_DISPLAY_FLAG_*
    private static final int PUBLIC = 1;
    private static final int PRESENTATION = 1 << 1;
    private static final int OWN_CONTENT_ONLY = 1 << 3;
    private static final int SUPPORTS_TOUCH = 1 << 6;
    /** Without it, apps can't start activities on the display. */
    private static final int TRUSTED = 1 << 10;

    // HardwareBuffer.USAGE_*. CPU access makes the allocator lay the pixels out in plain rows.
    private static final long CPU_READ_OFTEN = 3;
    private static final long GPU_SAMPLED_IMAGE = 1 << 8;
    /** The compositor holds up to two or three, one waits, and one is being acquired. */
    private static final int MAX_IMAGES = 6;

    /** Apps replace their windows; the desktop behind shouldn't flash through when they do. */
    private static final long HIDE_DELAY = 200;

    private static final long BUILT_IN_WAIT = 2000;

    private static String logFile;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private final TouchStream touches = new TouchStream(this);
    private final Runnable hide = new Runnable() {
        @Override
        public void run() {
            setVisible(false);
        }
    };
    private Panel panel;
    private ImageReader reader;
    private boolean behind;
    private int displayId;
    /** Android only keeps a weak reference to it. */
    private AppWindows windows;
    private Object inputManager;
    private Method injectInputEvent;
    private Method setDisplayId;
    private boolean injectionFailed;

    static void log(String message) {
        Log.i(TAG, message);
        if (logFile == null) return;
        try {
            FileWriter writer = new FileWriter(logFile, true);
            writer.write(new Date() + " " + message + "\n");
            writer.close();
        } catch (IOException ignored) {
        }
    }

    public static void main(String[] args) {
        try {
            logFile = args[2];
            Looper.prepareMainLooper();
            new Main().start(args[0], Integer.parseInt(args[1]), args.length < 4 || !args[3].equals("copy"));
            Looper.loop();
        } catch (Throwable e) {
            fail(e);
        }
    }

    private static void fail(Throwable e) {
        log("stopping: " + Log.getStackTraceString(e));
        setState("off");
        System.exit(1);
    }

    private static void setState(String state) {
        try {
            Properties.set(STATE, state);
        } catch (Exception e) {
            log("can't set " + STATE + ": " + e);
        }
    }

    private void start(String socketPath, int dpi, boolean allowSharing) throws Exception {
        final LocalSocket socket = new LocalSocket();
        socket.connect(new LocalSocketAddress(socketPath, LocalSocketAddress.Namespace.FILESYSTEM));
        final Transport transport = new SocketTransport(socket);
        panel = new Panel(transport, this, allowSharing, new File("/tmp"), new File("/dev"),
                new File("/data/local/tmp"));
        panel.open();

        reader = (ImageReader) ImageReader.class
                .getMethod("newInstance", int.class, int.class, int.class, int.class, long.class)
                .invoke(null, panel.width(), panel.height(), PixelFormat.RGBA_8888, MAX_IMAGES,
                        CPU_READ_OFTEN | GPU_SAMPLED_IMAGE);
        reader.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
            @Override
            public void onImageAvailable(ImageReader ignored) {
                nextFrame();
            }
        }, handler);

        Object thread = Class.forName("android.app.ActivityThread").getMethod("systemMain").invoke(null);
        Context context = (Context) thread.getClass().getMethod("getSystemContext").invoke(thread);
        DisplayManager displays = (DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
        prepareTouch();
        VirtualDisplay display = displays.createVirtualDisplay(DISPLAY_NAME, panel.width(), panel.height(), dpi,
                reader.getSurface(), PUBLIC | PRESENTATION | OWN_CONTENT_ONLY | SUPPORTS_TOUCH | TRUSTED);
        if (display == null) throw new IOException("Android made no display");
        displayId = display.getDisplay().getDisplayId();
        makeBuiltIn(displayId);
        try {
            windows = new AppWindows(displayId, handler, this);
            windows.start();
        } catch (Exception | LinkageError e) {
            log("can't watch the display's windows, so it always shows: " + e);
            shown(true);
        }

        // Events are read here and handled on the main thread, which owns the panel.
        Thread events = new Thread("wayland") {
            @Override
            public void run() {
                while (true) {
                    final byte[] bytes = new byte[4096];
                    int read;
                    try {
                        read = transport.read(bytes);
                    } catch (IOException e) {
                        read = -1;
                    }
                    final int length = read;
                    handler.post(new Runnable() {
                        @Override
                        public void run() {
                            received(bytes, length);
                        }
                    });
                    if (length < 0) return;
                }
            }
        };
        events.setDaemon(true);
        events.start();
        log("display " + displayId + " is ready: " + panel.width() + "x" + panel.height() + " at " + dpi + " dpi");
        setState("ready");
    }

    /** Has BuiltIn change the display's type before the app starts. Without it, it stays virtual, which many apps take too. */
    private static void makeBuiltIn(int display) {
        try {
            if (!Properties.get(BuiltIn.STATE).equals("waiting")) {
                log("apps will see a virtual display: nothing in Android's system server can change it");
                return;
            }
            // A Display keeps the type it had when it was made.
            Class<?> global = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Object displays = global.getMethod("getInstance").invoke(null);
            Method info = global.getMethod("getDisplayInfo", int.class);
            Field type = Class.forName("android.view.DisplayInfo").getField("type");
            Properties.set(BuiltIn.STATE, "wanted");
            long end = SystemClock.uptimeMillis() + BUILT_IN_WAIT;
            while (type.getInt(info.invoke(displays, display)) != BuiltIn.TYPE_INTERNAL) {
                if (SystemClock.uptimeMillis() > end || Properties.get(BuiltIn.STATE).equals("failed")) {
                    log("apps will see a virtual display: changing it " + Properties.get(BuiltIn.STATE));
                    return;
                }
                Thread.sleep(20);
            }
            log("apps will see a built-in display");
        } catch (Exception e) {
            log("apps may see a virtual display: " + e);
        }
    }

    private void received(byte[] bytes, int length) {
        try {
            if (length < 0) throw new IOException("the bottom screen's compositor went away");
            panel.received(bytes, length);
            if (behind) nextFrame();
        } catch (IOException e) {
            // Exiting also removes the display, so apps go back to one screen.
            fail(e);
        }
    }

    private void nextFrame() {
        try {
            Image image;
            try {
                image = reader.acquireLatestImage();
                behind = false;
            } catch (IllegalStateException e) {
                // Every image is with the compositor; the next one it returns makes room.
                behind = true;
                return;
            }
            if (image != null) panel.submit(new ImageFrame(image, panel.sharing()));
        } catch (IOException e) {
            fail(e);
        }
    }

    @Override
    public void notice(String message) {
        log(message);
    }

    @Override
    public void shown(boolean any) {
        handler.removeCallbacks(hide);
        if (any) setVisible(true);
        else handler.postDelayed(hide, HIDE_DELAY);
    }

    private void setVisible(boolean show) {
        try {
            if (panel.setVisible(show)) log(show ? "an app is on the second screen" : "the second screen is empty");
        } catch (IOException e) {
            fail(e);
        }
    }

    private void prepareTouch() throws Exception {
        Class<?> manager;
        try {
            manager = Class.forName("android.hardware.input.InputManagerGlobal");
        } catch (ClassNotFoundException e) {
            manager = Class.forName("android.hardware.input.InputManager");
        }
        inputManager = manager.getMethod("getInstance").invoke(null);
        injectInputEvent = manager.getMethod("injectInputEvent", InputEvent.class, int.class);
        setDisplayId = InputEvent.class.getMethod("setDisplayId", int.class);
    }

    @Override
    public void touchDown(int id, float x, float y) {
        touches.down(id, x, y, SystemClock.uptimeMillis());
    }

    @Override
    public void touchMove(int id, float x, float y) {
        touches.move(id, x, y, SystemClock.uptimeMillis());
    }

    @Override
    public void touchUp(int id) {
        touches.up(id, SystemClock.uptimeMillis());
    }

    @Override
    public void touchCancel() {
        touches.cancel(SystemClock.uptimeMillis());
    }

    @Override
    public void motion(int action, long downTime, long time, int count, int[] ids, float[] x, float[] y) {
        MotionEvent.PointerProperties[] properties = new MotionEvent.PointerProperties[count];
        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[count];
        for (int i = 0; i < count; i++) {
            properties[i] = new MotionEvent.PointerProperties();
            properties[i].id = ids[i];
            properties[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
            coords[i] = new MotionEvent.PointerCoords();
            coords[i].x = x[i];
            coords[i].y = y[i];
            coords[i].pressure = 1;
            coords[i].size = 1;
        }
        MotionEvent event = MotionEvent.obtain(downTime, time, action, count, properties, coords, 0, 0, 1, 1, 0, 0,
                InputDevice.SOURCE_TOUCHSCREEN, 0);
        try {
            setDisplayId.invoke(event, displayId);
            injectInputEvent.invoke(inputManager, event, 0); // without waiting for the app
        } catch (Exception e) {
            if (!injectionFailed) log("can't pass touches on: " + Log.getStackTraceString(e));
            injectionFailed = true;
        } finally {
            event.recycle();
        }
    }

    private static final class SocketTransport implements Transport {
        private final LocalSocket socket;
        private final InputStream in;
        private final OutputStream out;

        SocketTransport(LocalSocket socket) throws IOException {
            this.socket = socket;
            in = socket.getInputStream();
            out = socket.getOutputStream();
        }

        @Override
        public void write(byte[] data, FileDescriptor fd) throws IOException {
            if (fd == null) {
                out.write(data);
                return;
            }
            // The socket would send them again with every later write.
            socket.setFileDescriptorsForSend(new FileDescriptor[] {fd});
            try {
                out.write(data);
            } finally {
                socket.setFileDescriptorsForSend(null);
            }
        }

        @Override
        public int read(byte[] buffer) throws IOException {
            return in.read(buffer);
        }
    }
}
