package com.hivemc.chunker.conversion.encoding.bedrock.v1_17_30.writer;

import com.hivemc.chunker.conversion.encoding.base.Converter;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.BedrockResolvers;
import com.hivemc.chunker.conversion.encoding.bedrock.util.LevelDBChunkType;
import com.hivemc.chunker.conversion.encoding.bedrock.util.LevelDBKey;
import com.hivemc.chunker.conversion.intermediate.column.ChunkerColumn;
import com.hivemc.chunker.conversion.intermediate.column.chunk.ChunkerChunk;
import com.hivemc.chunker.conversion.intermediate.world.Dimension;
import com.hivemc.chunker.nbt.io.Writer;
import org.iq80.leveldb.DB;

public class ChunkWriter extends com.hivemc.chunker.conversion.encoding.bedrock.v1_17.writer.ChunkWriter {
    public ChunkWriter(Converter converter, BedrockResolvers resolvers, DB database, Dimension dimension, ChunkerColumn chunkerColumn) {
        super(converter, resolvers, database, dimension, chunkerColumn);
    }

    @Override
    protected void writePaletteHeader(Writer writer, ChunkerChunk chunk, int layers) throws Exception {
        writer.writeByte((byte) 9);
        writer.writeByte((byte) layers);
        writer.writeByte(chunk.getY());
    }

    @Override
    protected byte[] chunkKey(ChunkerChunk chunk) {
        return LevelDBKey.key(dimension, chunkerColumn.getPosition(), chunk.getY(), LevelDBChunkType.SUB_CHUNK_PREFIX);
    }
}
