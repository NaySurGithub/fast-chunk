package com.hivemc.chunker.conversion.encoding.base.reader;

import com.hivemc.chunker.conversion.intermediate.column.chunk.RegionCoordPair;
import com.hivemc.chunker.scheduling.function.ThrowableConsumer;
import com.hivemc.chunker.scheduling.task.Task;
import com.hivemc.chunker.scheduling.task.TaskWeight;
import it.unimi.dsi.fastutil.objects.ObjectOpenHashSet;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.Iterator;
import java.util.List;
import java.util.Set;
import java.util.function.Function;

/**
 * Limits the number of regions being decoded and written concurrently.
 */
public final class RegionBatchReader {
    public static final int MAX_IN_FLIGHT_REGIONS = 4;
    private static final int MAX_IN_FLIGHT_COLUMNS = 64;
    public static final Comparator<RegionCoordPair> REGION_ORDER = Comparator
            .comparingInt(RegionCoordPair::regionX)
            .thenComparingInt(RegionCoordPair::regionZ);

    private RegionBatchReader() {
    }

    /**
     * Start a batch, then wait for its reads and flushes before scheduling the next.
     * The scheduling task carries the progress weight of the regions still waiting.
     */
    public static void schedule(Iterator<RegionCoordPair> regions, int remaining, int limit,
                                Function<RegionCoordPair, Task<Void>> readRegion) {
        int weight = TaskWeight.NORMAL.getWeight() + TaskWeight.MEDIUM.getWeight();
        scheduleBatch(regions, remaining, limit, weight, "Scheduling next region batch", readRegion);
    }

    /**
     * Decode a window of nearby columns and let its downstream tasks drain before
     * moving on. Neighbour transformations can still retain columns at the edges.
     */
    public static <T> void scheduleColumns(Iterator<T> columns, int count,
                                           ThrowableConsumer<T> readColumn) {
        scheduleBatch(columns, count, MAX_IN_FLIGHT_COLUMNS, TaskWeight.NORMAL.getWeight(),
                "Scheduling next column batch",
                column -> Task.asyncConsume("Reading Column", TaskWeight.NORMAL, readColumn, column));
    }

    private static <T> void scheduleBatch(Iterator<T> entries, int remaining, int limit, int weight,
                                          String nextBatch, Function<T, Task<Void>> read) {
        List<Task<Void>> batch = new ArrayList<>(Math.min(remaining, limit));
        while (entries.hasNext() && batch.size() < limit) {
            Task<Void> reading = read.apply(entries.next());
            remaining--;
            if (reading != null) {
                batch.add(reading);
            }
        }

        if (entries.hasNext()) {
            int outstanding = remaining;
            int progressWeight = Math.toIntExact((long) outstanding * weight);
            Task.join(batch).then(nextBatch, new TaskWeight(progressWeight),
                    () -> scheduleBatch(entries, outstanding, limit, weight, nextBatch, read));
        }
    }

    /**
     * Order regions as a breadth-first walk over each connected component. This keeps the boundary between processed
     * and unprocessed regions compact, which limits the number of full columns retained for neighbour pre-transforms.
     */
    public static List<RegionCoordPair> orderRegions(Set<RegionCoordPair> regions) {
        List<RegionCoordPair> seeds = new ArrayList<>(regions);
        seeds.sort(REGION_ORDER);

        Set<RegionCoordPair> remaining = new ObjectOpenHashSet<>(regions);
        List<RegionCoordPair> ordered = new ArrayList<>(regions.size());

        for (RegionCoordPair seed : seeds) {
            if (!remaining.remove(seed)) continue;
            int next = ordered.size();
            ordered.add(seed);

            while (next < ordered.size()) {
                RegionCoordPair current = ordered.get(next++);

                for (int offsetZ = -1; offsetZ <= 1; offsetZ++) {
                    for (int offsetX = -1; offsetX <= 1; offsetX++) {
                        if (offsetX == 0 && offsetZ == 0) continue;

                        RegionCoordPair neighbor = new RegionCoordPair(current.regionX() + offsetX, current.regionZ() + offsetZ);
                        if (remaining.remove(neighbor)) ordered.add(neighbor);
                    }
                }
            }
        }

        return ordered;
    }

}
