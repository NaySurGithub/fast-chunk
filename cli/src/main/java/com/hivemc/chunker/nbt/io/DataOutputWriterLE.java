package com.hivemc.chunker.nbt.io;

import java.io.DataOutput;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.IntBuffer;

/**
 * Implements a DataOutput based writer which encodes using little endian.
 */
class DataOutputWriterLE implements Writer {
    private final DataOutput dataOutput;

    protected DataOutputWriterLE(DataOutput dataOutput) {
        this.dataOutput = dataOutput;
    }

    @Override
    public void writeShort(short value) throws IOException {
        dataOutput.writeShort(Short.reverseBytes(value));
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
        dataOutput.writeInt(Integer.reverseBytes(value));
    }

    @Override
    public void writeInts(int[] values) throws IOException {
        if (values.length < 16) {
            Writer.super.writeInts(values);
            return;
        }

        ByteBuffer bytes = NumericArrayBuffer.acquire(ByteOrder.LITTLE_ENDIAN);
        try {
            IntBuffer integers = bytes.asIntBuffer();
            for (int offset = 0; offset < values.length;) {
                int count = Math.min(integers.capacity(), values.length - offset);
                integers.clear();
                integers.put(values, offset, count);
                dataOutput.write(bytes.array(), 0, count * Integer.BYTES);
                offset += count;
            }
        } finally {
            NumericArrayBuffer.release(bytes);
        }
    }

    @Override
    public void writeUnsignedInt24(int value) throws IOException {
        dataOutput.writeByte((value));
        dataOutput.writeByte((value >> 8));
        dataOutput.writeByte((value >> 16));
    }

    @Override
    public void writeLong(long value) throws IOException {
        dataOutput.writeLong(Long.reverseBytes(value));
    }

    @Override
    public void writeFloat(float value) throws IOException {
        writeInt(Float.floatToIntBits(value));
    }

    @Override
    public void writeDouble(double value) throws IOException {
        writeLong(Double.doubleToLongBits(value));
    }
}
