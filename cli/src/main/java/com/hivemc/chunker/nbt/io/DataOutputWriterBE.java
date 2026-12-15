package com.hivemc.chunker.nbt.io;

import java.io.DataOutput;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.LongBuffer;

/**
 * Implements a DataOutput based writer which encodes using big endian.
 */
class DataOutputWriterBE implements Writer {
    protected final DataOutput dataOutput;

    protected DataOutputWriterBE(DataOutput dataOutput) {
        this.dataOutput = dataOutput;
    }

    @Override
    public void writeShort(short value) throws IOException {
        dataOutput.writeShort(value);
    }

    @Override
    public void writeBytes(byte[] value) throws IOException {
        dataOutput.write(value);
    }

    @Override
    public void writeByte(byte value) throws IOException {
        dataOutput.write(value);
    }

    @Override
    public void writeByte(int value) throws IOException {
        dataOutput.writeByte(value);
    }

    @Override
    public void writeInt(int value) throws IOException {
        dataOutput.writeInt(value);
    }

    @Override
    public void writeUnsignedInt24(int value) throws IOException {
        dataOutput.writeByte((value >> 16));
        dataOutput.writeByte((value >> 8));
        dataOutput.writeByte((value));
    }

    @Override
    public void writeLong(long value) throws IOException {
        dataOutput.writeLong(value);
    }

    @Override
    public void writeLongs(long[] values) throws IOException {
        if (values.length < 16) {
            Writer.super.writeLongs(values);
            return;
        }

        ByteBuffer bytes = NumericArrayBuffer.acquire(ByteOrder.BIG_ENDIAN);
        try {
            LongBuffer longs = bytes.asLongBuffer();
            for (int offset = 0; offset < values.length;) {
                int count = Math.min(longs.capacity(), values.length - offset);
                longs.clear();
                longs.put(values, offset, count);
                dataOutput.write(bytes.array(), 0, count * Long.BYTES);
                offset += count;
            }
        } finally {
            NumericArrayBuffer.release(bytes);
        }
    }

    @Override
    public void writeFloat(float value) throws IOException {
        dataOutput.writeFloat(value);
    }

    @Override
    public void writeDouble(double value) throws IOException {
        dataOutput.writeDouble(value);
    }
}
