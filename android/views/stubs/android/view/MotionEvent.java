package android.view;

public final class MotionEvent {
    public static final int ACTION_DOWN = 0;
    public static final int ACTION_UP = 1;
    public static final int ACTION_MOVE = 2;
    public static final int ACTION_CANCEL = 3;
    public static final int ACTION_POINTER_DOWN = 5;
    public static final int TOOL_TYPE_FINGER = 1;

    public static final class PointerProperties {
        public int id;
        public int toolType;
    }

    public static final class PointerCoords {
        public float x;
        public float y;
        public float pressure;
        public float size;
    }

    private final long downTime;
    private final long eventTime;
    private final int action;
    private final int pointerId;
    private float x;
    private float y;
    private final int metaState;
    private final int buttonState;
    private final int deviceId;
    private final int source;

    private MotionEvent(long downTime, long eventTime, int action, int pointerId, float x, float y,
                        int metaState, int buttonState, int deviceId, int source) {
        this.downTime = downTime;
        this.eventTime = eventTime;
        this.action = action;
        this.pointerId = pointerId;
        this.x = x;
        this.y = y;
        this.metaState = metaState;
        this.buttonState = buttonState;
        this.deviceId = deviceId;
        this.source = source;
    }

    public static MotionEvent obtain(long downTime, long eventTime, int action, float x, float y, int metaState) {
        return new MotionEvent(downTime, eventTime, action, 0, x, y, metaState, 0, 0, 0);
    }

    public static MotionEvent obtain(MotionEvent o) {
        return new MotionEvent(o.downTime, o.eventTime, o.action, o.pointerId, o.x, o.y,
                o.metaState, o.buttonState, o.deviceId, o.source);
    }

    public static MotionEvent obtain(long downTime, long eventTime, int action, int pointerCount,
                                     PointerProperties[] props, PointerCoords[] coords,
                                     int metaState, int buttonState, float xPrecision, float yPrecision,
                                     int deviceId, int edgeFlags, int source, int flags) {
        int id = (props != null && props.length > 0 && props[0] != null) ? props[0].id : 0;
        float px = (coords != null && coords.length > 0 && coords[0] != null) ? coords[0].x : 0f;
        float py = (coords != null && coords.length > 0 && coords[0] != null) ? coords[0].y : 0f;
        return new MotionEvent(downTime, eventTime, action, id, px, py, metaState, buttonState, deviceId, source);
    }

    public int getActionMasked() {
        return action & 0xff;
    }

    public float getX() {
        return x;
    }

    public float getY() {
        return y;
    }

    public float getX(int pointerIndex) {
        return x;
    }

    public float getY(int pointerIndex) {
        return y;
    }

    public int getPointerId(int pointerIndex) {
        return pointerId;
    }

    public int findPointerIndex(int id) {
        return id == pointerId ? 0 : -1;
    }

    public long getEventTime() {
        return eventTime;
    }

    public int getMetaState() {
        return metaState;
    }

    public int getButtonState() {
        return buttonState;
    }

    public int getDeviceId() {
        return deviceId;
    }

    public int getSource() {
        return source;
    }

    public void offsetLocation(float deltaX, float deltaY) {
        this.x += deltaX;
        this.y += deltaY;
    }

    public void recycle() {}
}
