package dcl.secondscreen;

import java.io.FileDescriptor;
import java.nio.ByteBuffer;

/** One finished picture of the Android display, R G B A in memory, held until close(). */
interface Frame {
    /** The same for every frame in the same buffer. */
    long bufferId();

    int width();

    int height();

    /** The buffer to share with the compositor, or null if only its pixels can be read. */
    FileDescriptor dmabuf();

    /** Bytes per row of dmabuf(). */
    int dmabufStride();

    ByteBuffer pixels();

    /** Bytes per row of pixels(). */
    int pixelsStride();

    void close();
}
