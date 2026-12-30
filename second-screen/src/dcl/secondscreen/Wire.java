package dcl.secondscreen;

import java.io.FileDescriptor;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.HashMap;
import java.util.Map;

/** Wayland's wire format: requests out, events in, and the ids both sides use. Not thread-safe. */
final class Wire {
    /** What an object does with its events. */
    interface Handler {
        void event(int opcode, Event event) throws IOException;
    }

    /** The arguments of one event, read in order. */
    static final class Event {
        private final ByteBuffer data;

        Event(ByteBuffer data) {
            this.data = data;
        }

        int integer() {
            return data.getInt();
        }

        /** A wl_fixed_t. */
        float fixed() {
            return data.getInt() / 256f;
        }

        String string() {
            int length = data.getInt();
            if (length == 0) return "";
            byte[] text = new byte[length - 1];
            data.get(text);
            data.position(data.position() + (((length + 3) & ~3) - text.length));
            return new String(text, StandardCharsets.UTF_8);
        }
    }

    /** One request being put together. */
    final class Request {
        private ByteBuffer data = ByteBuffer.allocate(64).order(ByteOrder.nativeOrder());
        private final int object;
        private final int opcode;
        private FileDescriptor fd;

        private Request(int object, int opcode) {
            this.object = object;
            this.opcode = opcode;
            data.position(8);
        }

        private void room(int bytes) {
            if (data.remaining() >= bytes) return;
            ByteBuffer larger = ByteBuffer.allocate((data.position() + bytes) * 2).order(ByteOrder.nativeOrder());
            data.flip();
            larger.put(data);
            data = larger;
        }

        Request integer(int value) {
            room(4);
            data.putInt(value);
            return this;
        }

        Request string(String value) {
            byte[] text = value.getBytes(StandardCharsets.UTF_8);
            int padded = (text.length + 1 + 3) & ~3;
            room(4 + padded);
            data.putInt(text.length + 1);
            data.put(text);
            for (int i = text.length; i < padded; i++) data.put((byte) 0);
            return this;
        }

        Request fd(FileDescriptor value) {
            fd = value;
            return this;
        }

        void send() throws IOException {
            int size = data.position();
            data.putInt(0, object);
            data.putInt(4, size << 16 | opcode);
            byte[] message = new byte[size];
            data.flip();
            data.get(message);
            transport.write(message, fd);
        }
    }

    private static final int DISPLAY = 1;

    private final Transport transport;
    private final Map<Integer, Handler> handlers = new HashMap<Integer, Handler>();
    private final ArrayDeque<Integer> freeIds = new ArrayDeque<Integer>();
    private int nextId = 2;
    private byte[] pending = new byte[0];

    Wire(Transport transport) {
        this.transport = transport;
        handlers.put(DISPLAY, new Handler() {
            @Override
            public void event(int opcode, Event event) throws IOException {
                if (opcode == 0) {
                    int object = event.integer();
                    int code = event.integer();
                    throw new IOException("compositor error on object " + object + ", code " + code + ": "
                            + event.string());
                }
                if (opcode == 1) freeIds.add(event.integer());
            }
        });
    }

    /** An id for a new object. */
    int create(Handler handler) {
        Integer id = freeIds.poll();
        if (id == null) id = nextId++;
        handlers.put(id, handler);
        return id;
    }

    /** Takes over an object the compositor made. */
    void adopt(int id, Handler handler) {
        handlers.put(id, handler);
    }

    /** Stops an object's events. Its id is free again only when the compositor says so. */
    void forget(int id) {
        handlers.remove(id);
    }

    Request request(int object, int opcode) {
        return new Request(object, opcode);
    }

    /** Asks for done to run once the compositor has handled everything sent so far. */
    void sync(final Runnable done) throws IOException {
        final int[] id = new int[1];
        id[0] = create(new Handler() {
            @Override
            public void event(int opcode, Event event) {
                forget(id[0]);
                done.run();
            }
        });
        request(DISPLAY, 0).integer(id[0]).send();
    }

    int registry(Handler handler) throws IOException {
        int id = create(handler);
        request(DISPLAY, 1).integer(id).send();
        return id;
    }

    /** Handles the events in the next length bytes from the socket, keeping any incomplete one. */
    void received(byte[] bytes, int length) throws IOException {
        byte[] all = new byte[pending.length + length];
        System.arraycopy(pending, 0, all, 0, pending.length);
        System.arraycopy(bytes, 0, all, pending.length, length);
        ByteBuffer data = ByteBuffer.wrap(all).order(ByteOrder.nativeOrder());
        int at = 0;
        while (all.length - at >= 8) {
            int object = data.getInt(at);
            int header = data.getInt(at + 4);
            int size = header >>> 16;
            if (size < 8) throw new IOException("bad event size " + size);
            if (all.length - at < size) break;
            Handler handler = handlers.get(object);
            if (handler != null) {
                ByteBuffer arguments = ByteBuffer.wrap(all, at + 8, size - 8).slice().order(ByteOrder.nativeOrder());
                handler.event(header & 0xffff, new Event(arguments));
            }
            at += size;
        }
        pending = new byte[all.length - at];
        System.arraycopy(all, at, pending, 0, pending.length);
    }

    /** Blocks for one read and handles what came. */
    void receive() throws IOException {
        byte[] buffer = new byte[4096];
        int length = transport.read(buffer);
        if (length < 0) throw new IOException("the compositor closed the connection");
        received(buffer, length);
    }
}
