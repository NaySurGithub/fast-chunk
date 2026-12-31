package com.hivemc.chunker.util;

/**
 * An sRGB color with an alpha channel. This replaces java.awt.Color, which needs the desktop libraries of the JDK.
 */
public final class Color {
    public static final Color WHITE = new Color(255, 255, 255);
    public static final Color BLACK = new Color(0, 0, 0);
    public static final Color RED = new Color(255, 0, 0);
    public static final Color GREEN = new Color(0, 255, 0);
    public static final Color BLUE = new Color(0, 0, 255);

    private final int argb;

    /**
     * Create an opaque color.
     *
     * @param rgb the combined red, green and blue components, other bits are ignored.
     */
    public Color(int rgb) {
        this(rgb, false);
    }

    /**
     * Create a color.
     *
     * @param argb     the combined components.
     * @param hasAlpha whether the highest bits hold the alpha component, otherwise the color is opaque.
     */
    public Color(int argb, boolean hasAlpha) {
        this.argb = hasAlpha ? argb : 0xFF000000 | argb;
    }

    /**
     * Create an opaque color from components between 0 and 255.
     */
    public Color(int red, int green, int blue) {
        this(red, green, blue, 255);
    }

    /**
     * Create a color from components between 0 and 255.
     */
    public Color(int red, int green, int blue, int alpha) {
        if (((red | green | blue | alpha) & ~255) != 0) {
            throw new IllegalArgumentException("Color parameter outside of expected range");
        }
        argb = alpha << 24 | red << 16 | green << 8 | blue;
    }

    public int getRed() {
        return argb >> 16 & 255;
    }

    public int getGreen() {
        return argb >> 8 & 255;
    }

    public int getBlue() {
        return argb & 255;
    }

    public int getAlpha() {
        return argb >>> 24;
    }

    /**
     * Get the combined alpha, red, green and blue components.
     */
    public int getRGB() {
        return argb;
    }

    @Override
    public boolean equals(Object other) {
        return other instanceof Color color && color.argb == argb;
    }

    @Override
    public int hashCode() {
        return argb;
    }

    @Override
    public String toString() {
        // Diagnostics have always used this form.
        return "java.awt.Color[r=" + getRed() + ",g=" + getGreen() + ",b=" + getBlue() + "]";
    }
}
