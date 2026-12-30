package dcl.secondscreen;

import java.io.FileDescriptor;
import java.io.IOException;
import java.lang.reflect.Field;

final class TestSocket implements Transport {
    static {
        System.load(System.getProperty("socket.library"));
    }

    private final int fd;

    TestSocket(String path) throws IOException {
        fd = connect(path);
        if (fd < 0) throw new IOException("can't connect to " + path);
    }

    private static native int connect(String path);

    private static native int send(int fd, byte[] data, int attached);

    private static native int receive(int fd, byte[] data);

    @Override
    public void write(byte[] data, FileDescriptor attached) throws IOException {
        int number = -1;
        if (attached != null) {
            try {
                Field field = FileDescriptor.class.getDeclaredField("fd");
                field.setAccessible(true);
                number = field.getInt(attached);
            } catch (ReflectiveOperationException e) {
                throw new IOException(e);
            }
        }
        if (send(fd, data, number) != data.length) throw new IOException("short write");
    }

    @Override
    public int read(byte[] buffer) {
        int length = receive(fd, buffer);
        return length <= 0 ? -1 : length;
    }
}
