package com.hivemc.chunker.conversion.intermediate.level.map;

import javax.imageio.ImageIO;
import java.awt.*;
import java.awt.image.BufferedImage;
import java.io.File;
import java.io.IOException;

/**
 * Reads images for in-game maps with the desktop libraries of the JDK.
 */
final class MapImageLoader {
    private MapImageLoader() {
    }

    /**
     * Load an image and resize it.
     *
     * @param file   the file to load.
     * @param width  the width of the map.
     * @param height the height of the map.
     * @return the pixels with 4 RGBA bytes each.
     * @throws IOException if the image could not be read.
     */
    static byte[] load(File file, int width, int height) throws IOException {
        // Read the image
        BufferedImage inputImage = ImageIO.read(file);

        // Check if it needs resizing
        if (inputImage.getWidth() != width || inputImage.getHeight() != height) {
            BufferedImage outputImage = new BufferedImage(width, height, BufferedImage.TYPE_INT_ARGB);

            // Draw the image to resize
            Graphics2D g2d = outputImage.createGraphics();
            g2d.setRenderingHint(RenderingHints.KEY_INTERPOLATION, RenderingHints.VALUE_INTERPOLATION_BICUBIC);
            g2d.drawImage(inputImage, 0, 0, width, height, null);
            g2d.dispose();

            // Replace the input with the resized one
            inputImage = outputImage;
        }

        // Convert the image to RGBA
        byte[] rgba = new byte[width * height * 4];
        int index = 0;
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                int color = inputImage.getRGB(x, y);
                rgba[index] = (byte) ((color >> 16) & 0xFF);
                rgba[index + 1] = (byte) ((color >> 8) & 0xFF);
                rgba[index + 2] = (byte) (color & 0xFF);
                rgba[index + 3] = ((color >> 24) & 0xFF) > 128 ? (byte) 255 : (byte) 0;
                index += 4;
            }
        }

        return rgba;
    }
}
