package dcl.secondscreen;

import android.content.Context;
import android.os.SystemClock;
import android.util.Log;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.Map;

/**
 * Makes Android call the second screen built-in. Some apps leave virtual displays alone, as they can be a
 * cast or a remote desktop, and Android has no way to make a display of another type.
 *
 * Runs in Android's system server, started by BuiltInProvider. Anything unexpected leaves the display as it is.
 */
final class BuiltIn {
    /** "waiting" once this runs, "wanted" when Main made its display, then "done" or "failed". */
    static final String STATE = "dcl.second_screen_type";

    private static final String TAG = Main.TAG;
    // Display.TYPE_* and DisplayAdapter.DISPLAY_DEVICE_EVENT_CHANGED
    static final int TYPE_INTERNAL = 1;
    private static final int TYPE_VIRTUAL = 5;
    private static final int CHANGED = 2;

    private static final long GIVE_UP = 120000;

    private BuiltIn() {
    }

    /** Android waits for this while it starts, so it must not block or throw. */
    static void start() {
        Thread thread = new Thread("dcl_second_screen") {
            @Override
            public void run() {
                try {
                    await();
                } catch (Throwable e) {
                    Log.w(TAG, "can't make the second screen built-in", e);
                    try {
                        Properties.set(STATE, "failed");
                    } catch (Throwable ignored) {
                    }
                }
            }
        };
        thread.setDaemon(true);
        thread.start();
    }

    private static void await() throws Exception {
        Properties.set(STATE, "waiting");
        long end = SystemClock.uptimeMillis() + GIVE_UP;
        while (!Properties.get(STATE).equals("wanted")) {
            if (SystemClock.uptimeMillis() > end) return;
            Thread.sleep(50);
        }
        change();
        Properties.set(STATE, "done");
    }

    private static void change() throws Exception {
        // The service itself, not a proxy, as this is its process.
        Object binder = Class.forName("android.os.ServiceManager").getMethod("getService", String.class)
                .invoke(null, Context.DISPLAY_SERVICE);
        Object service = get(binder, "this$0");
        Object adapter = get(service, "mVirtualDisplayAdapter");
        synchronized (get(service, "mSyncRoot")) {
            Object found = null;
            for (Object device : ((Map<?, ?>) get(adapter, "mVirtualDisplayDevices")).values()) {
                Object info = method(device.getClass(), "getDisplayDeviceInfoLocked").invoke(device);
                if (!Main.DISPLAY_NAME.equals(get(info, "name"))) continue;
                if (!Integer.valueOf(android.os.Process.SYSTEM_UID).equals(get(info, "ownerUid"))) continue;
                if (found != null) throw new IllegalStateException("two displays look like the second screen");
                found = device;
            }
            if (found == null) throw new IllegalStateException("the second screen is not there");
            Object info = get(found, "mInfo");
            if (!Integer.valueOf(TYPE_VIRTUAL).equals(get(info, "type"))) {
                throw new IllegalStateException("its type is " + get(info, "type"));
            }
            // Android looks for differences with the object it already has, so that one must not change.
            Constructor<?> make = info.getClass().getDeclaredConstructor();
            make.setAccessible(true);
            Object changed = make.newInstance();
            for (Field field : info.getClass().getDeclaredFields()) {
                if (Modifier.isStatic(field.getModifiers())) continue;
                field.setAccessible(true);
                field.set(changed, field.get(info));
            }
            field(info.getClass(), "type").setInt(changed, TYPE_INTERNAL);
            Method send = method(adapter.getClass(), "sendDisplayDeviceEventLocked",
                    found.getClass().getSuperclass(), int.class);
            field(found.getClass(), "mInfo").set(found, changed);
            send.invoke(adapter, found, CHANGED);
        }
    }

    private static Object get(Object object, String name) throws Exception {
        Object value = field(object.getClass(), name).get(object);
        if (value == null) throw new IllegalStateException(name + " is null");
        return value;
    }

    private static Field field(Class<?> type, String name) throws NoSuchFieldException {
        for (Class<?> c = type; c != null; c = c.getSuperclass()) {
            try {
                Field field = c.getDeclaredField(name);
                field.setAccessible(true);
                return field;
            } catch (NoSuchFieldException ignored) {
            }
        }
        throw new NoSuchFieldException(type.getName() + "." + name);
    }

    private static Method method(Class<?> type, String name, Class<?>... parameters) throws NoSuchMethodException {
        for (Class<?> c = type; c != null; c = c.getSuperclass()) {
            try {
                Method method = c.getDeclaredMethod(name, parameters);
                method.setAccessible(true);
                return method;
            } catch (NoSuchMethodException ignored) {
            }
        }
        throw new NoSuchMethodException(type.getName() + "." + name);
    }
}
