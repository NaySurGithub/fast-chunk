package com.hivemc.chunker.conversion.intermediate.column.chunk;

import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.ChunkerBlockIdentifier;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.Palette;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.SingleValuePalette;
import com.hivemc.chunker.util.ByteUtil;
import org.jetbrains.annotations.Nullable;

import java.util.Arrays;

/**
 * A chunk which is part of a ChunkerColumn.
 */
public class ChunkerChunk {
    private static final int LIGHT_BYTES = 2048;
    private byte y;
    private Palette<ChunkerBlockIdentifier> palette = SingleValuePalette.chunk(ChunkerBlockIdentifier.AIR);
    private byte[][] @Nullable [] blockLight;
    private byte[][] @Nullable [] skyLight;
    private byte @Nullable [] packedBlockLight;
    private byte @Nullable [] packedSkyLight;

    /**
     * Create a new chunk.
     *
     * @param y the position of the chunk.
     */
    public ChunkerChunk(byte y) {
        this.y = y;
    }

    /**
     * Get the Y position of this chunk in the column.
     *
     * @return the Y position.
     */
    public byte getY() {
        return y;
    }

    /**
     * Set the Y position of this chunk in the column.
     *
     * @param y the Y position.
     */
    public void setY(byte y) {
        this.y = y;
    }

    /**
     * Get the palette used for this chunk.
     *
     * @return the palette used for this chunk, empty if there is no blocks.
     */
    public Palette<ChunkerBlockIdentifier> getPalette() {
        return palette;
    }

    /**
     * Set the palette used for this chunk.
     *
     * @param palette the palette used for this chunk, null if there is no blocks.
     */
    public void setPalette(Palette<ChunkerBlockIdentifier> palette) {
        this.palette = palette;
    }

    /**
     * Get the block light for the chunk.
     *
     * @return a 16x16x16 array or null if not present.
     */
    public byte[][] @Nullable [] getBlockLight() {
        if (packedBlockLight != null) {
            blockLight = unpackLight(packedBlockLight);
            packedBlockLight = null;
        }
        return blockLight;
    }

    /**
     * Set the block light for the chunk.
     *
     * @param blockLight a 16x16x16 array or null if not present.
     */
    public void setBlockLight(byte[][] @Nullable [] blockLight) {
        this.blockLight = blockLight;
        packedBlockLight = null;
    }

    /**
     * Get the skylight for the chunk.
     *
     * @return a 16x16x16 array or null if not present.
     */
    public byte[][] @Nullable [] getSkyLight() {
        if (packedSkyLight != null) {
            skyLight = unpackLight(packedSkyLight);
            packedSkyLight = null;
        }
        return skyLight;
    }

    /**
     * Set the skylight for the chunk.
     *
     * @param skyLight a 16x16x16 array or null if not present.
     */
    public void setSkyLight(byte[][] @Nullable [] skyLight) {
        this.skyLight = skyLight;
        packedSkyLight = null;
    }

    /**
     * Store the Java NBT lighting bytes in Y/Z/X nibble order, taking ownership of the arrays.
     * The old mutable three-dimensional accessors still materialize the corresponding array on demand.
     */
    public void setPackedLight(byte @Nullable [] blockLight, byte @Nullable [] skyLight) {
        packedBlockLight = normalizeLight(blockLight);
        packedSkyLight = normalizeLight(skyLight);
        this.blockLight = null;
        this.skyLight = null;
    }

    public byte @Nullable [] getPackedBlockLight() {
        return blockLight == null ? packedBlockLight : ByteUtil.convertToNibbleArray(blockLight);
    }

    public byte @Nullable [] getPackedSkyLight() {
        return skyLight == null ? packedSkyLight : ByteUtil.convertToNibbleArray(skyLight);
    }

    public int getCombinedLight(int x, int y, int z) {
        int position = (y << 8) | (z << 4) | x;
        int block = blockLight != null ? blockLight[x][y][z] : readLight(packedBlockLight, position);
        int sky = skyLight != null ? skyLight[x][y][z] : readLight(packedSkyLight, position);
        return block + sky;
    }

    private static byte @Nullable [] normalizeLight(byte @Nullable [] light) {
        if (light == null || light.length == LIGHT_BYTES) return light;
        if (light.length < LIGHT_BYTES) {
            throw new ArrayIndexOutOfBoundsException("A light array requires " + LIGHT_BYTES + " bytes");
        }
        return Arrays.copyOf(light, LIGHT_BYTES);
    }

    private static byte[][][] unpackLight(byte[] packed) {
        byte[][][] expanded = new byte[16][16][16];
        for (int position = 0; position < LIGHT_BYTES * 2; position++) {
            expanded[position & 15][position >> 8][(position >> 4) & 15] = readLight(packed, position);
        }
        return expanded;
    }

    private static byte readLight(byte @Nullable [] packed, int position) {
        return packed == null ? 0 : ByteUtil.getNibbleFromByte(packed[position >> 1], (position & 1) == 0);
    }

    /**
     * Check whether this chunk is empty.
     *
     * @return true if the block only contains air.
     */
    public boolean isEmpty() {
        if (palette.isEmpty()) return true;

        // If the palette contains a not air block, it's not empty
        return !palette.containsKey(block -> !block.isAir());
    }
}
