package dcl.secondscreen;

import java.io.FileDescriptor;
import java.io.IOException;

/** A stream socket that can carry file descriptors. */
interface Transport {
    /** Sends all of data, with fd attached to it unless null. */
    void write(byte[] data, FileDescriptor fd) throws IOException;

    /** Reads up to buffer.length bytes; -1 once the other end is gone. */
    int read(byte[] buffer) throws IOException;
}
