package com.hivemc.chunker.conversion.encoding.base.reader;

import com.hivemc.chunker.scheduling.task.Environment;
import com.hivemc.chunker.scheduling.task.Task;
import com.hivemc.chunker.scheduling.task.TaskWeight;
import org.junit.jupiter.api.Test;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.stream.IntStream;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

class RegionBatchReaderTests {
    @Test
    void columnWindowWaitsForDownstreamWrites() throws Exception {
        int count = 130;
        CountDownLatch firstWindowRead = new CountDownLatch(64);
        CountDownLatch nextWindowStarted = new CountDownLatch(1);
        CountDownLatch releaseWrite = new CountDownLatch(1);
        AtomicReference<Throwable> failure = new AtomicReference<>();
        AtomicInteger completed = new AtomicInteger();

        Environment environment = Task.environment("Column window test", 4, failure::set, null);
        try {
            RegionBatchReader.scheduleColumns(IntStream.range(0, count).iterator(), count, column -> {
                if (column < 64) {
                    firstWindowRead.countDown();
                } else {
                    nextWindowStarted.countDown();
                }
                if (column == 0) {
                    Task.async("Writing column", TaskWeight.NORMAL, () -> {
                        if (!releaseWrite.await(10, TimeUnit.SECONDS)) {
                            throw new IllegalStateException("Timed out waiting to release the write");
                        }
                    });
                }
                completed.incrementAndGet();
            });

            assertTrue(firstWindowRead.await(10, TimeUnit.SECONDS));
            assertFalse(nextWindowStarted.await(150, TimeUnit.MILLISECONDS));
        } finally {
            releaseWrite.countDown();
            environment.close();
        }

        environment.future().get(10, TimeUnit.SECONDS);
        assertNull(failure.get());
        assertEquals(count, completed.get());
    }
}
