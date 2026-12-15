package com.hivemc.chunker.conversion.bedrock;

import org.iq80.leveldb.util.ZLib;
import org.junit.jupiter.api.Test;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Arrays;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertThrows;

class BedrockLevelDBCodecTests {
    @Test
    void decodesWrappedAndRawBlocksWithoutReusingReturnedBytes() throws IOException {
        for (boolean raw : new boolean[]{false, true}) {
            byte[] commonBlock = new byte[64 * 1024];
            byte[] oversizedBlock = new byte[300 * 1024];
            Arrays.fill(oversizedBlock, (byte) 42);

            ByteBuffer common = decodeFromDirectBuffer(commonBlock, raw);
            assertEquals(ByteBuffer.wrap(oversizedBlock), decodeFromDirectBuffer(oversizedBlock, raw));
            assertEquals(ByteBuffer.wrap(commonBlock), common);
        }
    }

    @Test
    void recoversFromTruncatedBlockOnTheSameThread() throws IOException {
        byte[] source = new byte[1024];
        byte[] compressed = new byte[2048];
        int length = ZLib.compress(source, 0, source.length, compressed, 0, true);
        assertThrows(IOException.class, () -> ZLib.uncompress(ByteBuffer.wrap(compressed, 0, length / 2), true));
        assertEquals(ByteBuffer.wrap(source), ZLib.uncompress(ByteBuffer.wrap(compressed, 0, length), true));
    }

    private static ByteBuffer decodeFromDirectBuffer(byte[] source, boolean raw) throws IOException {
        byte[] compressed = new byte[source.length + 64];
        int length = ZLib.compress(source, 0, source.length, compressed, 0, raw);
        ByteBuffer input = ByteBuffer.allocateDirect(length + 1);
        input.position(1);
        input.put(compressed, 0, length).flip().position(1);
        return ZLib.uncompress(input, raw);
    }
}
