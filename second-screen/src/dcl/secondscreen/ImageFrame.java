package dcl.secondscreen;

import android.media.Image;
import android.os.ParcelFileDescriptor;
import android.os.Parcelable;

import java.io.FileDescriptor;
import java.io.IOException;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;

/** A frame of the virtual display. */
final class ImageFrame implements Frame {
    private static Method getHardwareBuffer;
    private static Method getFence;
    private static Method awaitForever;

    private final Image image;
    private long id;
    private int stride;
    private ParcelFileDescriptor fd;

    ImageFrame(Image image, boolean share) {
        this.image = image;
        if (!share) return;
        try {
            if (getHardwareBuffer == null) {
                getHardwareBuffer = Image.class.getMethod("getHardwareBuffer");
                getFence = Image.class.getMethod("getFence");
                awaitForever = getFence.getReturnType().getMethod("awaitForever");
            }
            // The compositor isn't told about Android's fence, so the frame has to be finished first.
            Object fence = getFence.invoke(image);
            awaitForever.invoke(fence);
            ((AutoCloseable) fence).close();
            Object buffer = getHardwareBuffer.invoke(image);
            if (buffer == null) return;
            try {
                SharedBuffer shared = SharedBuffer.of((Parcelable) buffer, image.getWidth(), image.getHeight());
                if (shared == null) return;
                id = shared.id;
                stride = shared.stride;
                fd = shared.fd;
            } finally {
                ((AutoCloseable) buffer).close();
            }
        } catch (Exception e) {
            Main.log("can't share this frame's memory: " + e);
        }
    }

    @Override
    public long bufferId() {
        return id;
    }

    @Override
    public int width() {
        return image.getWidth();
    }

    @Override
    public int height() {
        return image.getHeight();
    }

    @Override
    public FileDescriptor dmabuf() {
        return fd == null ? null : fd.getFileDescriptor();
    }

    @Override
    public int dmabufStride() {
        return stride;
    }

    @Override
    public ByteBuffer pixels() {
        return image.getPlanes()[0].getBuffer();
    }

    @Override
    public int pixelsStride() {
        return image.getPlanes()[0].getRowStride();
    }

    @Override
    public void close() {
        image.close();
        if (fd == null) return;
        try {
            fd.close();
        } catch (IOException ignored) {
        }
    }
}
