package dcl.secondscreen;

/** android.os.SystemProperties, which apps can't see. */
final class Properties {
    private Properties() {
    }

    static String get(String name) throws Exception {
        return (String) Class.forName("android.os.SystemProperties").getMethod("get", String.class)
                .invoke(null, name);
    }

    static void set(String name, String value) throws Exception {
        Class.forName("android.os.SystemProperties").getMethod("set", String.class, String.class)
                .invoke(null, name, value);
    }
}
