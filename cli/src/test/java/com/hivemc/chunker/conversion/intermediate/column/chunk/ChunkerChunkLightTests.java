package com.hivemc.chunker.conversion.intermediate.column.chunk;

import com.hivemc.chunker.util.ByteUtil;
import org.junit.jupiter.api.Test;

import java.util.Random;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;

class ChunkerChunkLightTests {
    @Test
    void packedLightMatchesExpandedLightAndPreservesLegacyMutations() {
        byte[] block = new byte[2048];
        byte[] sky = new byte[2048];
        Random random = new Random(0);
        random.nextBytes(block);
        random.nextBytes(sky);
        ChunkerChunk chunk = new ChunkerChunk((byte) 0);
        chunk.setPackedLight(block, sky);

        for (int i = 0; i < 4096; i++) {
            boolean low = (i & 1) == 0;
            int expected = ByteUtil.getNibbleFromByte(block[i >> 1], low)
                    + ByteUtil.getNibbleFromByte(sky[i >> 1], low);
            assertEquals(expected, chunk.getCombinedLight(i & 15, i >> 8, (i >> 4) & 15));
        }
        assertArrayEquals(block, chunk.getPackedBlockLight());
        assertArrayEquals(sky, chunk.getPackedSkyLight());

        byte[][][] expanded = chunk.getBlockLight();
        expanded[0][0][0] = 15;
        assertEquals(15, chunk.getPackedBlockLight()[0] & 15);
        assertEquals(15 + (sky[0] & 15), chunk.getCombinedLight(0, 0, 0));
        assertArrayEquals(sky, chunk.getPackedSkyLight());
    }
}
