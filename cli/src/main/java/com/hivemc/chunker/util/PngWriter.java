package com.hivemc.chunker.util;

import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.zip.CRC32;
import java.util.zip.Deflater;
import java.util.zip.DeflaterOutputStream;

/**
 * Writes PNG images without the desktop libraries of the JDK.
 */
public final class PngWriter {
    private static final long SIGNATURE = 0x89504E470D0A1A0AL;

    private PngWriter() {
    }

    /**
     * Write an image with 8 bits per channel and transparency.
     *
     * @param file   the output file.
     * @param width  the width in pixels.
     * @param height the height in pixels.
     * @param argb   the pixels from the top left, row by row.
     * @throws IOException if the file could not be written.
     */
    public static void write(File file, int width, int height, int[] argb) throws IOException {
        var header = new ByteArrayOutputStream();
        try (var output = new DataOutputStream(header)) {
            output.writeInt(width);
            output.writeInt(height);
            output.write(new byte[]{8, 6, 0, 0, 0}); // 8 bits, RGBA, and the only compression, filter and layout methods
        }

        var pixels = new ByteArrayOutputStream();
        var deflater = new Deflater(Deflater.BEST_SPEED);
        try (var output = new DeflaterOutputStream(pixels, deflater)) {
            byte[] row = new byte[1 + width * 4]; // Starts with the filter type, which stays 0 for none
            for (int y = 0, pixel = 0; y < height; y++) {
                for (int x = 0, index = 1; x < width; x++, pixel++) {
                    int color = argb[pixel];
                    row[index++] = (byte) (color >> 16);
                    row[index++] = (byte) (color >> 8);
                    row[index++] = (byte) color;
                    row[index++] = (byte) (color >> 24);
                }
                output.write(row);
            }
        } finally {
            deflater.end();
        }

        try (var output = new DataOutputStream(new BufferedOutputStream(new FileOutputStream(file)))) {
            output.writeLong(SIGNATURE);
            writeChunk(output, "IHDR", header.toByteArray());
            writeChunk(output, "IDAT", pixels.toByteArray());
            writeChunk(output, "IEND", new byte[0]);
        }
    }

    private static void writeChunk(DataOutputStream output, String name, byte[] data) throws IOException {
        byte[] type = name.getBytes(StandardCharsets.US_ASCII);
        var checksum = new CRC32();
        checksum.update(type);
        checksum.update(data);
        output.writeInt(data.length);
        output.write(type);
        output.write(data);
        output.writeInt((int) checksum.getValue());
    }
}
