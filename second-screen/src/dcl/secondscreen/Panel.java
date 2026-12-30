package dcl.secondscreen;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.IntBuffer;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/**
 * The second screen as its compositor sees it: one fullscreen window that exists only while there is
 * something to show, so the compositor's own content is back when there isn't. Everything here runs on
 * one thread.
 */
final class Panel {
    interface Listener {
        void touchDown(int id, float x, float y);

        void touchMove(int id, float x, float y);

        void touchUp(int id);

        void touchCancel();

        void notice(String message);
    }

    // DRM fourccs, which wl_shm also uses for all but its first two formats.
    private static final int ABGR8888 = 0x34324241; // R G B A in memory
    private static final int XBGR8888 = 0x34324258;
    private static final int SHM_XRGB8888 = 1; // B G R X in memory; every compositor has it
    private static final long LINEAR = 0;
    private static final long IMPLICIT = 0x00ffffffffffffffL;
    private static final int SHM_BUFFERS = 3;
    /** More than an ImageReader ever cycles through; past it the display's buffers have been replaced. */
    private static final int MAX_SHARED = 16;

    private static final Wire.Handler IGNORE = new Wire.Handler() {
        @Override
        public void event(int opcode, Wire.Event event) {
        }
    };

    /** A wl_buffer, on a frame's own memory or on a copy. */
    private final class Buffer {
        int id;
        /** The frame the compositor is reading, or null. */
        Frame frame;
        boolean busy;
        /** For a copy, where its pixels go, and the wl_shm_pool on the same memory. */
        ByteBuffer memory;
        int pool;
    }

    private final Wire wire;
    private final Listener listener;
    private final File[] sharedMemoryFolders;
    private final Map<Long, Buffer> shared = new HashMap<Long, Buffer>();
    private final List<Buffer> copies = new ArrayList<Buffer>();
    private final List<Integer> shmFormats = new ArrayList<Integer>();

    private int registry;
    private int compositor;
    private int shm;
    private int wmBase;
    private int dmabuf;
    private int seat;
    private int touch;
    private int dmabufFormat;
    private long dmabufModifier;
    private int copyFormat = SHM_XRGB8888;

    private int outputWidth;
    private int outputHeight;
    private boolean outputSideways;
    private int width;
    private int height;

    private int surface;
    private int xdgSurface;
    private int toplevel;
    private int configuredWidth;
    private int configuredHeight;
    private boolean configured;

    private boolean visible;
    private boolean sharing;
    /** The newest frame, not yet shown. */
    private Frame latest;

    Panel(Transport transport, Listener listener, boolean allowSharing, File... sharedMemoryFolders) {
        this.wire = new Wire(transport);
        this.listener = listener;
        this.sharing = allowSharing;
        this.sharedMemoryFolders = sharedMemoryFolders;
    }

    int width() {
        return width;
    }

    int height() {
        return height;
    }

    /** Whether frames are shown from Android's own memory rather than a copy. */
    boolean sharing() {
        return sharing;
    }

    /** Connects and finds the panel's size, blocking until it is known. */
    void open() throws IOException {
        registry = wire.registry(new Wire.Handler() {
            @Override
            public void event(int opcode, Wire.Event event) throws IOException {
                if (opcode == 0) global(event.integer(), event.string(), event.integer());
            }
        });
        settle();
        settle(); // what the globals announce about themselves
        if (compositor == 0 || shm == 0 || wmBase == 0) {
            throw new IOException("the compositor lacks wl_compositor, wl_shm or xdg_wm_base");
        }

        // A window that never gets a buffer, only to be told its size.
        createWindow();
        while (!configured) wire.receive();
        width = configuredWidth;
        height = configuredHeight;
        String source = "its window size";
        if (width <= 1 || height <= 1) {
            width = outputSideways ? outputHeight : outputWidth;
            height = outputSideways ? outputWidth : outputHeight;
            source = "its output mode";
        }
        destroyWindow();
        if (width <= 1 || height <= 1) throw new IOException("the compositor gave no size");

        if (shmFormats.contains(XBGR8888)) copyFormat = XBGR8888;
        else if (shmFormats.contains(ABGR8888)) copyFormat = ABGR8888;
        if (dmabufFormat == 0) sharing = false;
        listener.notice("panel " + width + "x" + height + " from " + source + ", touch " + (touch != 0)
                + ", dmabuf " + (dmabufFormat != 0) + ", copies in format 0x" + Integer.toHexString(copyFormat));
    }

    /** Blocks for more events and handles them. */
    void receive() throws IOException {
        wire.receive();
    }

    void received(byte[] bytes, int length) throws IOException {
        wire.received(bytes, length);
    }

    /** Puts the window up or takes it down. Returns whether that changed anything. */
    boolean setVisible(boolean show) throws IOException {
        if (visible == show) return false;
        visible = show;
        if (show) {
            createWindow();
        } else {
            destroyWindow();
            listener.touchCancel();
        }
        return true;
    }

    /** Takes over a frame, and closes it when it is no longer needed. */
    void submit(Frame frame) throws IOException {
        if (latest != null) latest.close();
        latest = frame;
        present();
    }

    /** Lets go of every frame, once the connection is gone. */
    void release() {
        if (latest != null) latest.close();
        latest = null;
        for (Buffer buffer : shared.values()) {
            if (buffer.frame != null) buffer.frame.close();
            buffer.frame = null;
        }
    }

    /** Frames held, shown or waiting. */
    int held() {
        int count = latest != null ? 1 : 0;
        for (Buffer buffer : shared.values()) {
            if (buffer.frame != null) count++;
        }
        return count;
    }

    /** Blocks until the compositor has handled everything sent so far. */
    void settle() throws IOException {
        final boolean[] done = new boolean[1];
        wire.sync(new Runnable() {
            @Override
            public void run() {
                done[0] = true;
            }
        });
        while (!done[0]) wire.receive();
    }

    private int bind(int name, String type, int version, Wire.Handler handler) throws IOException {
        int id = wire.create(handler);
        wire.request(registry, 0).integer(name).string(type).integer(version).integer(id).send();
        return id;
    }

    private void global(int name, String type, int version) throws IOException {
        if (type.equals("wl_compositor") && compositor == 0) {
            compositor = bind(name, type, Math.min(version, 4), IGNORE);
        } else if (type.equals("wl_shm") && shm == 0) {
            shm = bind(name, type, 1, new Wire.Handler() {
                @Override
                public void event(int opcode, Wire.Event event) {
                    if (opcode == 0) shmFormats.add(event.integer());
                }
            });
        } else if (type.equals("xdg_wm_base") && wmBase == 0) {
            wmBase = bind(name, type, 1, new Wire.Handler() {
                @Override
                public void event(int opcode, Wire.Event event) throws IOException {
                    if (opcode == 0) wire.request(wmBase, 3).integer(event.integer()).send();
                }
            });
        } else if (type.equals("zwp_linux_dmabuf_v1") && dmabuf == 0 && version >= 3) {
            // Version 4 replaces these events with a table that needs a mapped file.
            dmabuf = bind(name, type, 3, new Wire.Handler() {
                @Override
                public void event(int opcode, Wire.Event event) {
                    if (opcode == 1) {
                        int format = event.integer();
                        long high = event.integer() & 0xffffffffL;
                        offerFormat(format, high << 32 | event.integer() & 0xffffffffL);
                    }
                }
            });
        } else if (type.equals("wl_output") && outputWidth == 0) {
            bind(name, type, 1, new Wire.Handler() {
                @Override
                public void event(int opcode, Wire.Event event) {
                    if (opcode == 0) {
                        for (int i = 0; i < 5; i++) event.integer();
                        event.string();
                        event.string();
                        outputSideways = (event.integer() & 1) != 0;
                    } else if (opcode == 1 && (event.integer() & 1) != 0) {
                        outputWidth = event.integer();
                        outputHeight = event.integer();
                    }
                }
            });
        } else if (type.equals("wl_seat") && seat == 0) {
            seat = bind(name, type, 1, new Wire.Handler() {
                @Override
                public void event(int opcode, Wire.Event event) throws IOException {
                    if (opcode == 0) setTouch((event.integer() & 4) != 0);
                }
            });
        }
    }

    /** Keeps the best way to share a frame's memory: X over A, as Android's screen is opaque. */
    private void offerFormat(int format, long modifier) {
        if (format != XBGR8888 && format != ABGR8888) return;
        if (modifier != LINEAR && modifier != IMPLICIT) return;
        boolean better = dmabufFormat == 0
                || dmabufModifier == IMPLICIT && modifier == LINEAR
                || dmabufModifier == modifier && format == XBGR8888;
        if (!better) return;
        dmabufFormat = format;
        dmabufModifier = modifier;
    }

    private void setTouch(boolean present) throws IOException {
        if (present && touch == 0) {
            touch = wire.create(new Wire.Handler() {
                @Override
                public void event(int opcode, Wire.Event event) {
                    touchEvent(opcode, event);
                }
            });
            wire.request(seat, 2).integer(touch).send();
        } else if (!present && touch != 0) {
            // Version 1 has no release request; its events just stop.
            wire.forget(touch);
            touch = 0;
            listener.touchCancel();
        }
    }

    private void touchEvent(int opcode, Wire.Event event) {
        if (opcode == 0) { // down
            event.integer();
            event.integer();
            int target = event.integer();
            int id = event.integer();
            float x = event.fixed();
            float y = event.fixed();
            if (target != 0 && target == surface) listener.touchDown(id, scaleX(x), scaleY(y));
        } else if (opcode == 1) { // up
            event.integer();
            event.integer();
            listener.touchUp(event.integer());
        } else if (opcode == 2) { // motion
            event.integer();
            int id = event.integer();
            float x = event.fixed();
            float y = event.fixed();
            listener.touchMove(id, scaleX(x), scaleY(y));
        } else if (opcode == 4) { // cancel
            listener.touchCancel();
        }
    }

    // Buffers are shown unscaled, so the surface is as large as the display. Android drops touches
    // on or past its far edges.
    private float scaleX(float x) {
        return Math.max(0, Math.min(x, width - 1));
    }

    private float scaleY(float y) {
        return Math.max(0, Math.min(y, height - 1));
    }

    private void createWindow() throws IOException {
        configured = false;
        configuredWidth = 0;
        configuredHeight = 0;
        surface = wire.create(IGNORE);
        wire.request(compositor, 0).integer(surface).send();
        xdgSurface = wire.create(new Wire.Handler() {
            @Override
            public void event(int opcode, Wire.Event event) throws IOException {
                if (opcode != 0) return;
                wire.request(xdgSurface, 4).integer(event.integer()).send();
                configured = true;
                present();
            }
        });
        wire.request(wmBase, 2).integer(xdgSurface).integer(surface).send();
        toplevel = wire.create(new Wire.Handler() {
            @Override
            public void event(int opcode, Wire.Event event) {
                if (opcode != 0) return;
                configuredWidth = event.integer();
                configuredHeight = event.integer();
            }
        });
        wire.request(xdgSurface, 1).integer(toplevel).send();
        // The name Armada's own Lepton gives its second screen; Armada's KWin knows it.
        wire.request(toplevel, 3).string("Waydroid").send();
        wire.request(toplevel, 2).string("Android second screen").send();
        wire.request(toplevel, 11).integer(0).send(); // fullscreen
        wire.request(surface, 6).send();
    }

    private void destroyWindow() throws IOException {
        destroy(toplevel, 0);
        destroy(xdgSurface, 0);
        destroy(surface, 0);
        toplevel = 0;
        xdgSurface = 0;
        surface = 0;
        configured = false;
    }

    private void destroy(int object, int opcode) throws IOException {
        wire.forget(object);
        wire.request(object, opcode).send();
    }

    /** Shows the newest frame if the window is ready and has a buffer for it. */
    private void present() throws IOException {
        if (!visible || !configured || latest == null) return;
        if (sharing && latest.dmabuf() != null) presentShared();
        else presentCopy();
    }

    private void presentShared() throws IOException {
        Long key = latest.bufferId();
        Buffer buffer = shared.get(key);
        if (buffer == null) {
            dropShared();
            share(key, latest);
            return;
        }
        if (buffer.id == 0) return; // the compositor is still looking at it
        // Android can't draw into a buffer the compositor still has, so this one is free.
        buffer.frame = latest;
        buffer.busy = true;
        latest = null;
        commit(buffer);
    }

    /** Offers a frame's memory to the compositor, and shows the newest frame once it has answered. */
    private void share(final Long key, Frame frame) throws IOException {
        if (shared.isEmpty()) {
            listener.notice("sharing Android's buffers: format 0x" + Integer.toHexString(dmabufFormat) + ", modifier 0x"
                    + Long.toHexString(dmabufModifier) + ", " + frame.dmabufStride() + " bytes per row");
        }
        final Buffer buffer = new Buffer();
        shared.put(key, buffer);
        final int[] params = new int[1];
        params[0] = wire.create(new Wire.Handler() {
            @Override
            public void event(int opcode, Wire.Event event) throws IOException {
                if (opcode == 0) {
                    buffer.id = event.integer();
                    wire.adopt(buffer.id, sharedReleased(buffer));
                } else {
                    listener.notice("the compositor can't read Android's buffers directly; copying them");
                    shared.remove(key);
                    sharing = false;
                }
                destroy(params[0], 0);
                present();
            }
        });
        wire.request(dmabuf, 1).integer(params[0]).send();
        wire.request(params[0], 1).fd(frame.dmabuf()).integer(0).integer(0).integer(frame.dmabufStride())
                .integer((int) (dmabufModifier >>> 32)).integer((int) dmabufModifier).send();
        wire.request(params[0], 2).integer(frame.width()).integer(frame.height()).integer(dmabufFormat)
                .integer(0).send();
    }

    /** Lets go of shared buffers Android no longer uses, once there are too many. */
    private void dropShared() throws IOException {
        if (shared.size() < MAX_SHARED) return;
        for (Iterator<Buffer> all = shared.values().iterator(); all.hasNext(); ) {
            Buffer buffer = all.next();
            if (buffer.busy || buffer.id == 0) continue;
            destroy(buffer.id, 0);
            all.remove();
        }
    }

    private void presentCopy() throws IOException {
        Buffer free = null;
        for (Buffer buffer : copies) {
            if (!buffer.busy) free = buffer;
        }
        if (free == null) {
            if (copies.size() == SHM_BUFFERS) return; // shown once one is released
            free = createCopy();
            copies.add(free);
        }
        copy(latest, free.memory);
        latest.close();
        latest = null;
        free.busy = true;
        // gamescope reads the pixels of each wl_buffer only once, so every frame needs a new one.
        free.id = wire.create(copyReleased(free));
        wire.request(free.pool, 0).integer(free.id).integer(0).integer(width).integer(height)
                .integer(width * 4).integer(copyFormat).send();
        commit(free);
    }

    private Buffer createCopy() throws IOException {
        int stride = width * 4;
        IOException failure = new IOException("no folder for shared memory");
        for (File folder : sharedMemoryFolders) {
            File file;
            try {
                file = File.createTempFile("dcl-second-screen", null, folder);
            } catch (IOException e) {
                failure = e;
                continue;
            }
            RandomAccessFile memory = new RandomAccessFile(file, "rw");
            try {
                file.delete();
                memory.setLength((long) stride * height);
                MappedByteBuffer mapped = memory.getChannel()
                        .map(FileChannel.MapMode.READ_WRITE, 0, (long) stride * height);
                final Buffer buffer = new Buffer();
                buffer.memory = mapped;
                buffer.pool = wire.create(IGNORE);
                wire.request(shm, 0).integer(buffer.pool).fd(memory.getFD()).integer(stride * height).send();
                return buffer;
            } finally {
                memory.close();
            }
        }
        throw failure;
    }

    private void copy(Frame frame, ByteBuffer to) {
        ByteBuffer from = frame.pixels();
        int fromStride = frame.pixelsStride();
        int columns = Math.min(width, frame.width());
        int rows = Math.min(height, frame.height());
        if (copyFormat != SHM_XRGB8888) {
            for (int row = 0; row < rows; row++) {
                ByteBuffer line = from.duplicate();
                line.limit(row * fromStride + columns * 4);
                line.position(row * fromStride);
                to.position(row * width * 4);
                to.put(line);
            }
            return;
        }
        IntBuffer source = from.duplicate().order(ByteOrder.LITTLE_ENDIAN).asIntBuffer();
        IntBuffer target = to.duplicate().order(ByteOrder.LITTLE_ENDIAN).asIntBuffer();
        int[] line = new int[columns];
        for (int row = 0; row < rows; row++) {
            source.position(row * (fromStride / 4));
            source.get(line);
            for (int i = 0; i < columns; i++) {
                int pixel = line[i];
                line[i] = pixel & 0xff00ff00 | (pixel & 0xff) << 16 | pixel >>> 16 & 0xff;
            }
            target.position(row * width);
            target.put(line);
        }
    }

    private Wire.Handler copyReleased(final Buffer buffer) {
        return new Wire.Handler() {
            @Override
            public void event(int opcode, Wire.Event event) throws IOException {
                buffer.busy = false;
                destroy(buffer.id, 0);
                present();
            }
        };
    }

    private Wire.Handler sharedReleased(final Buffer buffer) {
        return new Wire.Handler() {
            @Override
            public void event(int opcode, Wire.Event event) throws IOException {
                buffer.busy = false;
                if (buffer.frame != null) buffer.frame.close();
                buffer.frame = null;
                present();
            }
        };
    }

    private void commit(Buffer buffer) throws IOException {
        wire.request(surface, 1).integer(buffer.id).integer(0).integer(0).send();
        wire.request(surface, 2).integer(0).integer(0).integer(width).integer(height).send();
        wire.request(surface, 6).send();
    }
}
