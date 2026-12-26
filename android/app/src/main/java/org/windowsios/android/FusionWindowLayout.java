package org.windowsios.android;

/** Geometry shared by floating presenters and their input mapping. */
final class FusionWindowLayout {
    static int[] point(float x, float y, int viewWidth, int viewHeight, int imageWidth, int imageHeight) {
        if (!Float.isFinite(x) || !Float.isFinite(y) || viewWidth <= 0 || viewHeight <= 0 ||
            imageWidth <= 0 || imageHeight <= 0) return null;
        double scale = Math.min((double)viewWidth / imageWidth, (double)viewHeight / imageHeight);
        double width = imageWidth * scale, height = imageHeight * scale;
        double left = (viewWidth - width) / 2, top = (viewHeight - height) / 2;
        if (x < left || y < top || x >= left + width || y >= top + height) return null;
        return new int[]{(int)((x - left) * 100000 / width), (int)((y - top) * 100000 / height)};
    }

    static void frame(int width, int height, int encodedBytes) {
        if (width <= 0 || height <= 0 || width > 640 || height > 640 ||
            encodedBytes <= 0 || encodedBytes > 128 * 1024)
            throw new IllegalArgumentException("Invalid live frame");
    }
}
