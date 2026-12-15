package com.hivemc.chunker.nbt.io;

import org.jetbrains.annotations.NotNull;

import java.io.DataInput;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.LongBuffer;

/**
 * Implements a DataInput based reader which decodes using big endian.
 */
class DataInputReaderBE implements Reader {
    protected final DataInput dataInput;

    protected DataInputReaderBE(DataInput dataInput) {
        this.dataInput = dataInput;
    }

    @Override
    public short readShort() throws IOException {
        return dataInput.readShort();
    }

    @Override
    public void readBytes(byte @NotNull [] array) throws IOException {
        dataInput.readFully(array);
    }

    @Override
    public byte readByte() throws IOException {
        return dataInput.readByte();
    }

    @Override
    public int readUnsignedByte() throws IOException {
        return dataInput.readUnsignedByte();
    }

    @Override
    public int readInt() throws IOException {
        return dataInput.readInt();
    }

    @Override
    public int readUnsignedInt24() throws IOException {
        byte byte1 = dataInput.readByte();
        byte byte2 = dataInput.readByte();
        byte byte3 = dataInput.readByte();
        return (byte1 & 0xff) << 16 | (byte2 & 0xff) << 8 | byte3 & 0xff;
    }

    @Override
    public long readLong() throws IOException {
        return dataInput.readLong();
    }

    @Override
    public void readLongs(long[] array) throws IOException {
        if (array.length < 16) {
            Reader.super.readLongs(array);
            return;
        }

        ByteBuffer bytes = NumericArrayBuffer.acquire(ByteOrder.BIG_ENDIAN);
        try {
            LongBuffer longs = bytes.asLongBuffer();
            for (int offset = 0; offset < array.length;) {
                int count = Math.min(longs.capacity(), array.length - offset);
                dataInput.readFully(bytes.array(), 0, count * Long.BYTES);
                longs.clear();
                longs.get(array, offset, count);
                offset += count;
            }
        } finally {
            NumericArrayBuffer.release(bytes);
        }
    }

    @Override
    public float readFloat() throws IOException {
        return dataInput.readFloat();
    }

    @Override
    public double readDouble() throws IOException {
        return dataInput.readDouble();
    }
}
