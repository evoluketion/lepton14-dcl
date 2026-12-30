package dcl.secondscreen;

import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.util.Arrays;

/**
 * Drives a Panel with frames of one color each: PanelTest SOCKET STEP...
 * share/copy   whether frames offer their memory (first)
 * show, hide   as an app's window comes and goes
 * N            submits a frame whose red is N, in buffer N % 10
 * wait         handles events until the compositor has nothing more to say
 */
public final class PanelTest implements Panel.Listener, TouchStream.Sink {
    private final TouchStream touches = new TouchStream(this);

    public static void main(String[] args) throws Exception {
        new PanelTest().run(args);
    }

    private void run(String[] args) throws Exception {
        final Panel panel = new Panel(new TestSocket(args[0]), this, args[1].equals("share"),
                new File("/nonexistent"), new File("/tmp"));
        panel.open();
        try {
            for (String step : Arrays.copyOfRange(args, 2, args.length)) {
                if (step.equals("show")) panel.setVisible(true);
                else if (step.equals("hide")) panel.setVisible(false);
                else if (step.startsWith("hold")) Thread.sleep(Integer.parseInt(step.substring(4)));
                else if (step.equals("wait")) {
                    for (int i = 0; i < 3; i++) panel.settle(); // each answer can lead to more requests
                }
                else panel.submit(new Color(Integer.parseInt(step), panel.width(), panel.height(), panel.sharing()));
            }
            System.out.println("held " + panel.held());
        } catch (IOException e) {
            System.out.println("failed: " + e.getMessage());
        }
        panel.release();
        System.out.println("held " + panel.held() + ", open frames " + Color.open);
    }

    @Override
    public void touchDown(int id, float x, float y) {
        touches.down(id, x, y, 1);
    }

    @Override
    public void touchMove(int id, float x, float y) {
        touches.move(id, x, y, 1);
    }

    @Override
    public void touchUp(int id) {
        touches.up(id, 1);
    }

    @Override
    public void touchCancel() {
        touches.cancel(1);
    }

    @Override
    public void motion(int action, long downTime, long time, int count, int[] ids, float[] x, float[] y) {
        StringBuilder text = new StringBuilder("touch " + (action & 0xff) + " index " + (action >> 8));
        for (int i = 0; i < count; i++) text.append(" ").append(ids[i]).append("@").append(x[i]).append(",").append(y[i]);
        System.out.println(text);
    }

    @Override
    public void notice(String message) {
        System.out.println(message);
    }

    /** A picture with padded rows, as graphics memory has: red varies, green 2, blue 3, and a different last pixel. */
    private static final class Color implements Frame {
        static int open;
        private final int red;
        private final int width;
        private final int height;
        private final int stride;
        private final ByteBuffer pixels;
        private RandomAccessFile file;
        private boolean closed;

        Color(int red, int width, int height, boolean share) throws IOException {
            this.red = red;
            this.width = width;
            this.height = height;
            stride = width * 4 + 64;
            pixels = ByteBuffer.allocateDirect(stride * height);
            for (int row = 0; row < height; row++) {
                for (int i = 0; i < width; i++) {
                    pixels.position(row * stride + i * 4);
                    pixels.put((byte) red).put((byte) 2).put((byte) 3).put((byte) 255);
                }
            }
            pixels.position((height - 1) * stride + (width - 1) * 4);
            pixels.put((byte) 9).put((byte) 8).put((byte) 7);
            pixels.clear();
            open++;
            if (!share) return;
            File path = File.createTempFile("frame", null);
            file = new RandomAccessFile(path, "rw");
            path.delete();
            file.getChannel().write(pixels.duplicate());
        }

        @Override
        public long bufferId() {
            return red % 10;
        }

        @Override
        public int width() {
            return width;
        }

        @Override
        public int height() {
            return height;
        }

        @Override
        public FileDescriptor dmabuf() {
            try {
                return file == null ? null : file.getFD();
            } catch (IOException e) {
                throw new IllegalStateException(e);
            }
        }

        @Override
        public int dmabufStride() {
            return stride;
        }

        @Override
        public ByteBuffer pixels() {
            if (closed) throw new IllegalStateException("closed");
            return pixels;
        }

        @Override
        public int pixelsStride() {
            return stride;
        }

        @Override
        public void close() {
            if (closed) throw new IllegalStateException("closed twice");
            closed = true;
            open--;
            try {
                if (file != null) file.close();
            } catch (IOException e) {
                throw new IllegalStateException(e);
            }
        }
    }
}
