package org.iq80.leveldb.util;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.zip.DataFormatException;
import java.util.zip.Deflater;
import java.util.zip.Inflater;

/**
 * Zlib codec for the bundled iq80 LevelDB 1.1.0 table reader and writer.
 *
 * The shaded CLI supplies this implementation of the library's codec API to
 * avoid repeatedly allocating and copying growing buffers for highly compressed blocks.
 */
public final class ZLib {
    private static final ThreadLocal<Inflater> ZLIB = ThreadLocal.withInitial(Inflater::new);
    private static final ThreadLocal<Inflater> RAW = ThreadLocal.withInitial(() -> new Inflater(true));
    private static final ThreadLocal<Deflater> ZLIB_ENCODER = ThreadLocal.withInitial(Deflater::new);
    private static final ThreadLocal<Deflater> RAW_ENCODER =
            ThreadLocal.withInitial(() -> new Deflater(Deflater.DEFAULT_COMPRESSION, true));
    private static final ThreadLocal<byte[]> SCRATCH = ThreadLocal.withInitial(() -> new byte[128 * 1024]);

    private ZLib() {
    }

    public static ByteBuffer uncompress(ByteBuffer input, boolean raw) throws IOException {
        Inflater inflater = (raw ? RAW : ZLIB).get();
        byte[] output = SCRATCH.get();
        int length = 0;
        try {
            inflater.setInput(input);
            while (!inflater.finished()) {
                if (length == output.length) {
                    int capacity = output.length + (output.length >>> 1);
                    if (capacity <= output.length) throw new IOException("Inflated block is too large");
                    output = Arrays.copyOf(output, capacity);
                }
                int count = inflater.inflate(output, length, output.length - length);
                if (count == 0 && !inflater.finished()) {
                    throw new IOException("Incomplete compressed LevelDB block");
                }
                length += count;
            }
            // LevelDB can keep this block in its cache after the next decode on this thread.
            return ByteBuffer.wrap(Arrays.copyOf(output, length));
        } catch (DataFormatException e) {
            throw new IOException(e);
        } finally {
            inflater.reset();
        }
    }

    public static int compress(byte[] input, int offset, int length, byte[] output, int outputOffset,
                               boolean raw) throws IOException {
        Deflater encoder = (raw ? RAW_ENCODER : ZLIB_ENCODER).get();
        try {
            encoder.setInput(input, offset, length);
            encoder.finish();
            return encoder.deflate(output, outputOffset, output.length - outputOffset);
        } finally {
            encoder.reset();
        }
    }
}
