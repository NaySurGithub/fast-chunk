package com.hivemc.chunker.nbt.io;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Scratch space for fixed-width NBT arrays. Each worker retains at most one buffer.
 */
final class NumericArrayBuffer {
    private static final int BUFFER_BYTES = 8192;
    private static final ThreadLocal<NumericArrayBuffer> LOCAL =
            ThreadLocal.withInitial(NumericArrayBuffer::new);

    private final ByteBuffer bytes = ByteBuffer.allocate(BUFFER_BYTES);
    private boolean inUse;

    private NumericArrayBuffer() {
    }

    static ByteBuffer acquire(ByteOrder order) {
        NumericArrayBuffer local = LOCAL.get();
        if (local.inUse) {
            // A custom DataInput or DataOutput may invoke the codec again on this thread.
            return ByteBuffer.allocate(BUFFER_BYTES).order(order);
        }
        local.inUse = true;
        return local.bytes.clear().order(order);
    }

    static void release(ByteBuffer bytes) {
        NumericArrayBuffer local = LOCAL.get();
        if (bytes == local.bytes) local.inUse = false;
    }
}
