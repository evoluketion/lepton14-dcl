package dcl.secondscreen;

import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.Parcelable;

/**
 * The memory behind a HardwareBuffer. Java can't ask for it, but parcelling the buffer writes it out:
 * GraphicBuffer::flatten in frameworks/native, wrapped by Parcel::write(FlattenableHelperInterface).
 * That is the byte length and the number of descriptors, 13 ints (magic, width, height, stride in
 * pixels, format, layers, usage, id high, id low, generation, descriptors, ints, usage high), the
 * allocator's own ints, then the descriptors, of which the first is the pixels'.
 */
final class SharedBuffer {
    private static final int MAGIC = 'G' << 24 | 'B' << 16 | '0' << 8 | '1';
    private static final int HEADER = 13;

    final long id;
    final int stride;
    final ParcelFileDescriptor fd;

    private SharedBuffer(long id, int stride, ParcelFileDescriptor fd) {
        this.id = id;
        this.stride = stride;
        this.fd = fd;
    }

    /** Null if this Android writes buffers in some other way. */
    static SharedBuffer of(Parcelable hardwareBuffer, int width, int height) {
        Parcel parcel = Parcel.obtain();
        try {
            hardwareBuffer.writeToParcel(parcel, 0);
            parcel.setDataPosition(0);
            int length = parcel.readInt();
            int descriptors = parcel.readInt();
            if (length < HEADER * 4 || descriptors < 1 || parcel.readInt() != MAGIC) return null;
            if (parcel.readInt() != width || parcel.readInt() != height) return null;
            int stride = parcel.readInt() * 4;
            parcel.readInt();
            parcel.readInt();
            parcel.readInt();
            long id = (long) parcel.readInt() << 32 | parcel.readInt() & 0xffffffffL;
            if (stride < width * 4) return null;
            parcel.setDataPosition(8 + (length + 3 & ~3));
            ParcelFileDescriptor fd = parcel.readFileDescriptor();
            return fd == null ? null : new SharedBuffer(id, stride, fd);
        } finally {
            parcel.recycle();
        }
    }
}
