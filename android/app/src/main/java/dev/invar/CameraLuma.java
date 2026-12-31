package dev.invar;

import java.nio.ByteBuffer;

/** The one-shot Y plane mailbox, shared between the app, camera and lifecycle threads. */
final class CameraLuma {
    static final class Frame {
        final int width, height;
        final byte[] data;

        Frame(int width, int height, byte[] data) {
            this.width = width;
            this.height = height;
            this.data = data;
        }
    }

    static final class Request {
        final int maxDim;

        Request(int maxDim) {
            this.maxDim = maxDim;
        }
    }

    private int epoch;
    private Request pending;
    private Frame ready;

    synchronized int epoch() {
        return epoch;
    }

    synchronized void request(double maxDim) {
        pending = new Request(maxDim > 0 ? Math.max(1, (int) maxDim) : 0);
        ready = null;
    }

    synchronized Request pending(int source) {
        return source == epoch ? pending : null;
    }

    synchronized boolean publish(int source, Request request, Frame frame) {
        if (source != epoch || request == null || pending != request) return false;
        pending = null;
        ready = frame;
        return true;
    }

    synchronized Frame take() {
        Frame frame = ready;
        ready = null;
        return frame;
    }

    synchronized void reset() {
        epoch++;
        pending = null;
        ready = null;
    }

    /** Clockwise buffer rotation to the current display, before any preview mirroring. */
    static int rotation(int sensorDegrees, int displayDegrees, boolean front) {
        return (sensorDegrees + (front ? displayDegrees : -displayDegrees) + 360) % 360;
    }

    static boolean swapsAxes(int rotation) {
        return rotation == 90 || rotation == 270;
    }

    /** Sample the cropped Y plane into packed, upright rows. The plane may end at its last pixel. */
    static Frame copy(ByteBuffer y, int rowStride, int pixelStride, int left, int top, int width, int height,
                      int rotation, int maxDim) {
        if (width <= 0 || height <= 0 || left < 0 || top < 0 || rowStride <= 0 || pixelStride <= 0
                || rotation < 0 || rotation >= 360 || rotation % 90 != 0) return null;
        long lastColumn = ((long) left + width - 1) * pixelStride;
        long lastRow = (long) top + height - 1;
        if (lastColumn >= rowStride || lastColumn >= y.remaining()
                || lastRow > (y.remaining() - 1L - lastColumn) / rowStride) return null;

        int uprightW = swapsAxes(rotation) ? height : width;
        int uprightH = swapsAxes(rotation) ? width : height;
        int longSide = Math.max(uprightW, uprightH);
        int w = uprightW, h = uprightH;
        if (maxDim > 0 && maxDim < longSide) {
            w = Math.max(1, (int) (((long) uprightW * maxDim + longSide / 2) / longSide));
            h = Math.max(1, (int) (((long) uprightH * maxDim + longSide / 2) / longSide));
        }
        long area = (long) w * h;
        if (area > Integer.MAX_VALUE - 8) return null;

        byte[] data = new byte[(int) area];
        int origin = (int) (y.position() + (long) top * rowStride + (long) left * pixelStride);
        if (pixelStride == 1) {
            ByteBuffer rows = y.duplicate();
            if (rotation == 0 && w == width && h == height) {
                for (int j = 0; j < h; j++) {
                    rows.position(origin + j * rowStride);
                    rows.get(data, j * w, w);
                }
                return new Frame(w, h, data);
            }
            byte[] rowBuf = new byte[width];
            if (rotation == 0 || rotation == 180) {
                int[] xMap = new int[w];
                for (int i = 0; i < w; i++) {
                    int sx = (int) ((long) i * width / w);
                    xMap[i] = rotation == 0 ? sx : (width - 1 - sx);
                }
                for (int j = 0; j < h; j++) {
                    int sy = (int) ((long) j * height / h);
                    int srcY = rotation == 0 ? sy : (height - 1 - sy);
                    rows.position(origin + srcY * rowStride);
                    rows.get(rowBuf, 0, width);
                    int dstRow = j * w;
                    for (int i = 0; i < w; i++) {
                        data[dstRow + i] = rowBuf[xMap[i]];
                    }
                }
            } else {
                int[] xMap = new int[h];
                for (int j = 0; j < h; j++) {
                    int sx = (int) ((long) j * width / h);
                    xMap[j] = rotation == 90 ? sx : (width - 1 - sx);
                }
                for (int i = 0; i < w; i++) {
                    int sy = (int) ((long) i * height / w);
                    int srcY = rotation == 90 ? (height - 1 - sy) : sy;
                    rows.position(origin + srcY * rowStride);
                    rows.get(rowBuf, 0, width);
                    for (int j = 0; j < h; j++) {
                        data[j * w + i] = rowBuf[xMap[j]];
                    }
                }
            }
            return new Frame(w, h, data);
        }

        // Start at the source corner of the upright image and walk its axes in source strides.
        int stepX = pixelStride, stepY = rowStride;
        switch (rotation) {
            case 90:
                origin += (height - 1) * rowStride;
                stepX = -rowStride;
                stepY = pixelStride;
                break;
            case 180:
                origin += (height - 1) * rowStride + (width - 1) * pixelStride;
                stepX = -pixelStride;
                stepY = -rowStride;
                break;
            case 270:
                origin += (width - 1) * pixelStride;
                stepX = rowStride;
                stepY = -pixelStride;
                break;
            default:
                break;
        }
        for (int j = 0; j < h; j++) {
            int row = origin + (int) ((long) j * uprightH / h) * stepY;
            for (int i = 0; i < w; i++) {
                data[j * w + i] = y.get(row + (int) ((long) i * uprightW / w) * stepX);
            }
        }
        return new Frame(w, h, data);
    }

    /** Keep the SurfaceTexture crop, replace its camera rotation/mirror, and keep the normal GL Y flip. */
    static void orientPreview(float[] matrix, int rotation) {
        float x0 = matrix[0], x1 = matrix[4], y0 = matrix[1], y1 = matrix[5];
        matrix[12] += Math.min(0, x0) + Math.min(0, x1);
        matrix[13] += Math.max(0, y0) + Math.max(0, y1);
        matrix[0] = Math.abs(x0) + Math.abs(x1);
        matrix[5] = -Math.abs(y0) - Math.abs(y1);
        matrix[1] = matrix[4] = 0;

        // Sample the inverse of the desired clockwise rotation in the texture's Y-up coordinates.
        for (int i = 0; i < 4; i++) {
            float x = matrix[i], y = matrix[4 + i];
            switch (rotation) {
                case 90:
                    matrix[i] = y;
                    matrix[4 + i] = -x;
                    matrix[12 + i] += x;
                    break;
                case 180:
                    matrix[i] = -x;
                    matrix[4 + i] = -y;
                    matrix[12 + i] += x + y;
                    break;
                case 270:
                    matrix[i] = -y;
                    matrix[4 + i] = x;
                    matrix[12 + i] += y;
                    break;
                default:
                    break;
            }
        }
    }
}
