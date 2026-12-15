package com.hivemc.chunker.conversion.encoding.bedrock.util;

import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.EmptyPalette;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.Palette;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.ShortBasedPalette;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.SingleValuePalette;
import com.hivemc.chunker.nbt.io.Writer;
import com.hivemc.chunker.scheduling.function.ThrowableConsumer;
import com.hivemc.chunker.scheduling.function.ThrowableFunction;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * Util methods for writing various types of Bedrock palettes.
 */
public class PaletteUtil {
    private static final int[] SINGLE_VALUE_WORDS = new int[4096 / Integer.SIZE];

    /**
     * The supported bits per entry that a palette can contain.
     */
    public static final int[] BITS_PER_ENTRY = {1, 2, 3, 4, 5, 6, 8, 16};

    /**
     * The ID for the special empty palette.
     */
    public static final int EMPTY_PALETTE_BITS = 127;

    /**
     * Read a chunk based palette (16x16x16).
     *
     * @param buffer           the input buffer.
     * @param readPaletteEntry a function to read a palette entry, providing whether runtime encoding is enabled as a
     *                         parameter
     * @param <T>              the type the palette reads.
     * @return the read palette.
     * @throws Exception if it failed to read.
     */
    public static <T> Palette<T> readChunkPalette(ByteBuffer buffer, ThrowableFunction<Boolean, T> readPaletteEntry) throws Exception {
        int paletteData = buffer.get() & 0xFF;
        int bitsPerEntry = paletteData >> 1;

        // Return the empty palette if this palette has no value
        if (bitsPerEntry == EMPTY_PALETTE_BITS) {
            return EmptyPalette.chunk();
        }

        // Calculate how many valuesPerWord
        int valuesPerWord = bitsPerEntry == 0 ? 0 : (int) Math.floor(32D / bitsPerEntry); // Word is 4 bytes
        int wordSize = valuesPerWord == 0 ? 0 : (int) Math.ceil(4096D / valuesPerWord);
        boolean runtimeEncoding = (paletteData & 0x1) != 0;

        // Record where we are as we'll read the keys first (skipping the words)
        int beforeWords = buffer.position();
        buffer.position(beforeWords + (wordSize * 4));

        // Read the palette before we read the blocks (as we can determine if it's useful to read the blocks)
        int size = bitsPerEntry == 0 ? 1 : buffer.getInt();

        // If by chance it's empty, return the empty palette
        if (size == 0) return EmptyPalette.chunk();

        // If it has a single value, then it is a single value palette
        if (size == 1) return SingleValuePalette.chunk(readPaletteEntry.apply(runtimeEncoding));

        // Collect all the keys
        List<T> keys = new ArrayList<>(size);
        for (int j = 0; j < size; j++) {
            keys.add(readPaletteEntry.apply(runtimeEncoding));
        }

        // Position the buffer back to before the words (values)
        int afterKeys = buffer.position();
        buffer.position(beforeWords);

        // Read the padded words in X/Z/Y order. Shifting the current word
        // avoids recalculating the position inside it for every block.
        short[][][] values = new short[16][16][16];
        int mask = (1 << bitsPerEntry) - 1;
        for (int word = 0, index = 0; word < wordSize; word++) {
            int value = buffer.getInt();
            int end = Math.min(index + valuesPerWord, 4096);
            for (; index < end; index++) {
                values[index >> 8][index & 15][(index >> 4) & 15] = (short) (value & mask);
                value >>>= bitsPerEntry;
            }
        }

        // Put the buffer back to the end
        buffer.position(afterKeys);

        return new ShortBasedPalette<>(keys, values);
    }

    /**
     * Write a chunk based palette (16x16x16).
     *
     * @param writer            the writer to output to.
     * @param palette           the palette to write.
     * @param runtimeEncoding   whether runtime encoding is being used.
     * @param supportsEmpty     whether the empty palette ID is supported (127) otherwise it will write empty entries.
     * @param writePaletteEntry a function to write a palette entry.
     * @param <T>               the type the palette writes.
     * @throws Exception if it failed to write.
     */
    public static <T> void writeChunkPalette(Writer writer, Palette<T> palette, boolean runtimeEncoding, boolean supportsEmpty, ThrowableConsumer<T> writePaletteEntry) throws Exception {
        // If it supports empty write it
        boolean emptyPalette = palette.isEmpty();
        if (supportsEmpty && emptyPalette) {
            // Write palette info (127)
            writer.writeByte((byte) ((runtimeEncoding ? (byte) 1 : (byte) 0) | EMPTY_PALETTE_BITS << 1));
            return;
        }

        // Calculate bitsPerBlock,
        // https://github.com/mjungnickel18/papyruscs/blob/master/Maploader/World/World.cs#L251
        int index = 0;
        int bitsPerBlock = BITS_PER_ENTRY[index];
        if (!emptyPalette) {
            while (palette.getKeyCount() > 1 << bitsPerBlock) bitsPerBlock = BITS_PER_ENTRY[++index];
        }

        // A one-bit palette with at most one entry always contains only zero indexes.
        writer.writeByte((byte) ((runtimeEncoding ? 1 : 0) | bitsPerBlock << 1));
        if (bitsPerBlock == 1 && palette.getKeyCount() <= 1) {
            writer.writeInts(SINGLE_VALUE_WORDS);
        } else {
            int blocksPerWord = Integer.SIZE / bitsPerBlock;
            int wordCount = (4096 + blocksPerWord - 1) / blocksPerWord;
            int[] words = new int[wordCount];
            if (palette instanceof ShortBasedPalette<T> shortBasedPalette) {
                short[][][] values = shortBasedPalette.getValues();
                int maxValue = (1 << bitsPerBlock) - 1;
                int indexInChunk = 0;
                for (int wordIndex = 0; wordIndex < wordCount; wordIndex++) {
                    int word = 0;
                    int count = Math.min(blocksPerWord, 4096 - indexInChunk);
                    for (int blockIndex = 0; blockIndex < count; blockIndex++) {
                        int y = indexInChunk & 0xF;
                        int z = (indexInChunk >> 4) & 0xF;
                        int x = indexInChunk >> 8;
                        word |= (values[x][y][z] & maxValue) << (bitsPerBlock * blockIndex);
                        indexInChunk++;
                    }
                    words[wordIndex] = word;
                }
            }
            writer.writeInts(words);
        }

        // Write each palette entry
        int keyCount = palette.getKeyCount();
        writer.writeInt(keyCount);

        if (keyCount > 0) {
            for (int keyIndex = 0; keyIndex < keyCount; keyIndex++) {
                writePaletteEntry.accept(palette.getKey(keyIndex));
            }
        }
    }
}
