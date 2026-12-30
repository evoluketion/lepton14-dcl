package dcl.secondscreen;

/** Turns separate touch points into the gestures Android expects: numbered pointers in one stream. */
final class TouchStream {
    interface Sink {
        /** One MotionEvent, with the first count entries of the arrays. */
        void motion(int action, long downTime, long time, int count, int[] ids, float[] x, float[] y);
    }

    static final int DOWN = 0;
    static final int UP = 1;
    static final int MOVE = 2;
    static final int CANCEL = 3;
    static final int POINTER_DOWN = 5;
    static final int POINTER_UP = 6;
    private static final int INDEX_SHIFT = 8;
    private static final int MAX = 10;

    private final Sink sink;
    private final int[] touches = new int[MAX];
    private final int[] ids = new int[MAX];
    private final float[] x = new float[MAX];
    private final float[] y = new float[MAX];
    private int count;
    private long downTime;

    TouchStream(Sink sink) {
        this.sink = sink;
    }

    void down(int touch, float atX, float atY, long time) {
        if (count == MAX || find(touch) >= 0) return;
        if (count == 0) downTime = time;
        int id = 0;
        for (int i = 0; i < count; i++) {
            if (ids[i] == id) {
                id++;
                i = -1;
            }
        }
        touches[count] = touch;
        ids[count] = id;
        x[count] = atX;
        y[count] = atY;
        count++;
        send(count == 1 ? DOWN : POINTER_DOWN | (count - 1) << INDEX_SHIFT, time);
    }

    void move(int touch, float atX, float atY, long time) {
        int at = find(touch);
        if (at < 0) return;
        x[at] = atX;
        y[at] = atY;
        send(MOVE, time);
    }

    void up(int touch, long time) {
        int at = find(touch);
        if (at < 0) return;
        send(count == 1 ? UP : POINTER_UP | at << INDEX_SHIFT, time);
        count--;
        for (int i = at; i < count; i++) {
            touches[i] = touches[i + 1];
            ids[i] = ids[i + 1];
            x[i] = x[i + 1];
            y[i] = y[i + 1];
        }
    }

    void cancel(long time) {
        if (count == 0) return;
        send(CANCEL, time);
        count = 0;
    }

    private int find(int touch) {
        for (int i = 0; i < count; i++) {
            if (touches[i] == touch) return i;
        }
        return -1;
    }

    private void send(int action, long time) {
        sink.motion(action, downTime, time, count, ids, x, y);
    }
}
