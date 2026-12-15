package com.hivemc.chunker.conversion.encoding.java.base.reader;

import com.hivemc.chunker.conversion.encoding.base.Converter;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.JavaResolvers;
import com.hivemc.chunker.conversion.intermediate.column.ChunkerColumn;
import com.hivemc.chunker.conversion.intermediate.column.chunk.ChunkerChunk;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.ChunkerBlockIdentifier;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.ShortBasedPalette;
import com.hivemc.chunker.nbt.tags.collection.CompoundTag;
import com.hivemc.chunker.util.ByteUtil;
import com.hivemc.chunker.util.LegacyIdentifier;

/**
 * A reader for Java chunks.
 */
public class JavaChunkReader {
    protected final Converter converter;
    protected final JavaResolvers resolvers;
    protected final ChunkerColumn column;
    protected final ChunkerChunk chunk;

    /**
     * Create a new java chunk reader.
     *
     * @param converter the converter instance.
     * @param resolvers the resolvers to use.
     * @param column    the column the chunk belongs to.
     * @param chunk     the chunk instance.
     */
    public JavaChunkReader(Converter converter, JavaResolvers resolvers, ChunkerColumn column, ChunkerChunk chunk) {
        this.converter = converter;
        this.resolvers = resolvers;
        this.column = column;
        this.chunk = chunk;
    }

    /**
     * Read a chunk from Java NBT.
     *
     * @param nbt the chunk NBT.
     */
    public void readChunk(CompoundTag nbt) {
        readPalette(nbt);
        if (converter.shouldProcessLighting()) {
            readLighting(nbt);
        }
    }

    /**
     * Read the palette from the chunk.
     *
     * @param nbt the chunk NBT.
     */
    protected void readPalette(CompoundTag nbt) {
        byte[] blocks = nbt.getByteArray("Blocks", null);
        if (blocks == null) {
            // If there's no blocks use an air palette
            chunk.setPalette(ChunkerBlockIdentifier.AIR.asFilledChunkPalette());
            return;
        }

        // Gather the data
        byte[] data = nbt.getByteArray("Data", null);
        byte[] extraData = nbt.getByteArray("Add", null);

        ShortBasedPalette<LegacyIdentifier> intPalette = new ShortBasedPalette<>(16, 16);
        for (int i = 0; i < 4096; i++) {
            // Co-ords
            int x = i & 0xF;
            int z = (i >> 4) & 0xF;
            int y = (i >> 8) & 0xF;

            // Nibble (half-byte arrays)
            int nibbleIndex = i >> 1;
            boolean lowestBits = (i & 1) == 0;

            // Extra data used for blocks over 255
            byte extraByte = 0;
            if (extraData != null) {
                extraByte = ByteUtil.getNibbleFromByte(extraData[nibbleIndex], lowestBits);
            }

            // Create a legacy identifier, pairing the id and data
            LegacyIdentifier identifier = new LegacyIdentifier(
                    (blocks[i] & 0xFF | ((extraByte & 0xFF) << 8)),
                    data == null ? 0 : ByteUtil.getNibbleFromByte(data[nibbleIndex], lowestBits)
            );

            // Set the entry
            intPalette.set(x, y, z, identifier);
        }

        // Remap the palette and set it
        chunk.setPalette(intPalette.map(resolvers::readBlock));
    }

    /**
     * Read the lighting data from the chunk.
     *
     * @param nbt the chunk NBT.
     */
    protected void readLighting(CompoundTag nbt) {
        chunk.setPackedLight(nbt.getByteArray("BlockLight", null), nbt.getByteArray("SkyLight", null));
    }
}
