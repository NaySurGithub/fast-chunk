package com.hivemc.chunker.conversion.encoding.java.base.reader;

import com.hivemc.chunker.conversion.encoding.base.Converter;
import com.hivemc.chunker.conversion.encoding.base.reader.RegionBatchReader;
import com.hivemc.chunker.conversion.encoding.base.reader.WorldReader;
import com.hivemc.chunker.conversion.encoding.java.base.reader.util.MCAReader;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.JavaResolvers;
import com.hivemc.chunker.conversion.handlers.ColumnConversionHandler;
import com.hivemc.chunker.conversion.handlers.WorldConversionHandler;
import com.hivemc.chunker.conversion.intermediate.column.chunk.ChunkCoordPair;
import com.hivemc.chunker.conversion.intermediate.column.chunk.RegionCoordPair;
import com.hivemc.chunker.conversion.intermediate.world.ChunkerWorld;
import com.hivemc.chunker.conversion.intermediate.world.Dimension;
import com.hivemc.chunker.nbt.tags.collection.CompoundTag;
import com.hivemc.chunker.scheduling.task.ProgressiveTask;
import com.hivemc.chunker.scheduling.task.Task;
import com.hivemc.chunker.scheduling.task.TaskWeight;
import it.unimi.dsi.fastutil.ints.IntArrayList;
import it.unimi.dsi.fastutil.objects.ObjectOpenHashSet;
import org.jetbrains.annotations.Nullable;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * A reader for Java worlds.
 */
public class JavaWorldReader implements WorldReader {
    protected final Converter converter;
    protected final JavaResolvers resolvers;
    protected final File dimensionFolder;
    protected final Dimension dimension;

    /**
     * Create a new world reader.
     *
     * @param converter       the converter instance.
     * @param resolvers       the resolvers to use.
     * @param dimensionFolder the dimension folder to read data from.
     * @param dimension       the dimension being read.
     */
    public JavaWorldReader(Converter converter, JavaResolvers resolvers, File dimensionFolder, Dimension dimension) {
        this.converter = converter;
        this.resolvers = resolvers;
        this.dimensionFolder = dimensionFolder;
        this.dimension = dimension;
    }

    @Override
    public void readWorld(WorldConversionHandler worldConversionHandler) {
        Set<RegionCoordPair> regions = new ObjectOpenHashSet<>();
        ChunkerWorld chunkerWorld = new ChunkerWorld(
                dimension,
                regions
        );

        // Get each region file and loop through
        File[] folders = getMCAFolders();
        Set<String> knownRegionFiles = new ObjectOpenHashSet<>();

        for (File folder : folders) {
            File[] regionFiles = folder.listFiles((parent, fileName) -> fileName.endsWith(".mca"));
            if (regionFiles != null) {
                for (File regionFile : regionFiles) {
                    String[] parts = regionFile.getName().split("\\.");
                    if (parts.length != 4 || regionFile.length() < 4096) continue;

                    // Add to the known files
                    knownRegionFiles.add(regionFile.getAbsolutePath());

                    // Parse and add the region
                    try {
                        int x = Integer.parseInt(parts[1]);
                        int z = Integer.parseInt(parts[2]);

                        // Add to the list of regions
                        regions.add(new RegionCoordPair(x, z));
                    } catch (NumberFormatException e) {
                        // Ignore the region file
                    }
                }
            }
        }

        // Copy the regions for reading of the world
        HashSet<RegionCoordPair> regionsCopy = new HashSet<>(regions);

        // Submit world info (done before column reading)
        Task<ColumnConversionHandler> convertWorld = worldConversionHandler.convertWorld(chunkerWorld);

        // Handle the reading of the regions
        Task<Void> regionProcessing = convertWorld.thenConsume("Reading regions", TaskWeight.HIGHER, (columnConversionHandler) -> {
            if (columnConversionHandler == null) return; // This can be null if the columns aren't handled by the reader

            // Read the regions
            ProgressiveTask<Void> readingRegionFiles = Task.async("Reading region files", TaskWeight.HIGHER, () -> readRegionFiles(regionsCopy, knownRegionFiles, columnConversionHandler));

            // Call the flush task after all the region files have been read
            readingRegionFiles.then("Flushing columns", TaskWeight.MEDIUM, columnConversionHandler::flushColumns);
        });

        // When the region processing is done flush the world
        regionProcessing.then("Flushing world", TaskWeight.MEDIUM, () -> worldConversionHandler.flushWorld(chunkerWorld));
    }

    /**
     * Read all the region files and submit the columns.
     *
     * @param regions                 the region co-ordinates to read.
     * @param knownRegionFiles        a set of files which can be valid .mca files (exist and are bigger than 4096 bytes)
     * @param columnConversionHandler the handler to submit the columns to.
     */
    protected void readRegionFiles(Set<RegionCoordPair> regions, Set<String> knownRegionFiles, ColumnConversionHandler columnConversionHandler) {
        List<RegionCoordPair> ordered = RegionBatchReader.orderRegions(regions);
        RegionBatchReader.schedule(ordered.iterator(), ordered.size(), RegionBatchReader.MAX_IN_FLIGHT_REGIONS, region -> {
            if (!converter.shouldProcessRegion(dimension, region)) return null;

            File[] regionFiles = getRegionFiles(region, knownRegionFiles);
            return Task.async("Reading region file", TaskWeight.NORMAL,
                            () -> readRegion(regionFiles, region, columnConversionHandler))
                    .thenConsume("Closing region readers", TaskWeight.NONE, this::closeReaders)
                    .then("Region - Flushing", TaskWeight.MEDIUM,
                            () -> columnConversionHandler.flushRegion(region));
        });
    }

    /**
     * Close all the MCAReaders in an array.
     *
     * @param mcaReaders the readers.
     */
    protected void closeReaders(MCAReader[] mcaReaders) {
        // Loop through all the readers and close them
        for (MCAReader mcaReader : mcaReaders) {
            if (mcaReader == null) continue;
            try {
                mcaReader.close();
            } catch (IOException e) {
                converter.logNonFatalException(e);
            }
        }
    }

    /**
     * Get all the folders which contain MCA files for this dimension.
     *
     * @return an array of all the folders (to be combined).
     */
    protected File[] getMCAFolders() {
        // Base version only uses region folder
        return new File[]{resolvers.javaLevelDirectoryResolver().getDimensionRegionDirectory(dimensionFolder)};
    }

    /**
     * Get a list of all the valid MCA files for a region.
     *
     * @param region     the region co-ordinates.
     * @param knownFiles a hashset of absolute paths to known files within the MCAFolders.
     * @return an array of all the matching .mca files, null entries are used when the file isn't present.
     */
    protected @Nullable File[] getRegionFiles(RegionCoordPair region, Set<String> knownFiles) {
        File[] folders = getMCAFolders();
        File[] files = new File[folders.length];

        // Create a path for each MCA folder
        File[] mcaFolders = getMCAFolders();
        for (int i = 0; i < mcaFolders.length; i++) {
            File folder = mcaFolders[i];
            File temp = new File(folder, "r." + region.regionX() + "." + region.regionZ() + ".mca");

            // Only add the file if it's known to exist
            if (knownFiles.contains(temp.getAbsolutePath())) {
                files[i] = temp;
            }
        }

        // Return the files
        return files;
    }

    /**
     * Read a region file.
     *
     * @param regionFiles             the region files which should be read for the region (e.g. entities in later
     *                                versions).
     * @param region                  the region co-ordinates.
     * @param columnConversionHandler the conversion handler to submit the read columns to.
     * @return the MCAReaders associated with the region.
     */
    @SuppressWarnings("resource")
    protected MCAReader[] readRegion(@Nullable File[] regionFiles, RegionCoordPair region, ColumnConversionHandler columnConversionHandler) {
        int regionFilesCount = regionFiles.length;
        MCAReader[] mcaReaders = new MCAReader[regionFilesCount];

        // Open all our required files
        boolean foundValidFile = false;
        for (int i = 0; i < regionFilesCount; i++) {
            File file = regionFiles[i];

            // Skip if the file doesn't exist / is invalid
            if (file == null) continue;

            // Otherwise open a random access file
            try {
                mcaReaders[i] = new MCAReader(converter, file);
                foundValidFile = true;
            } catch (FileNotFoundException e) {
                // Ignored, it'll be null if this happens
            }
        }

        // Don't continue if there's no files to read
        if (!foundValidFile) {
            converter.logNonFatalException(new Exception("Misnamed region file for " + dimension + ", " + region));
            return mcaReaders;
        }

        // Stage 1. Collect all known offsets
        int[][] positionsToOffsets = new int[1024][];
        for (int regionFileIndex = 0; regionFileIndex < regionFilesCount; regionFileIndex++) {
            MCAReader mcaReader = mcaReaders[regionFileIndex];
            if (mcaReader == null) continue;

            try {
                // Read the header which contains the chunk offsets
                int[] offsets = mcaReader.readOffsetTable();
                for (int i = 0; i < offsets.length; i++) {
                    int offset = offsets[i];

                    // Only record the offset if it's more than 0, the first 4096 is the header, so it's invalid to be there
                    if (offset > 0) {
                        if (positionsToOffsets[i] == null) positionsToOffsets[i] = new int[regionFilesCount];
                        positionsToOffsets[i][regionFileIndex] = offset;
                    }
                }
            } catch (Exception e) {
                converter.logNonFatalException(e);
            }
        }

        // Traverse neighbouring columns together so transformations can release
        // completed columns instead of accumulating scattered neighbours.
        IntArrayList positions = new IntArrayList();
        for (int position = 0; position < positionsToOffsets.length; position++) {
            if (positionsToOffsets[position] != null) positions.add(position);
        }

        RegionBatchReader.scheduleColumns(positions.iterator(), positions.size(), position -> {
            ChunkCoordPair coordinates = region.getChunk(position & 31, position >> 5);
            if (!converter.shouldProcessColumn(dimension, coordinates)) return;

            int[] columnFileOffsets = positionsToOffsets[position];
            CompoundTag[] compoundTags = new CompoundTag[regionFilesCount];
            for (int regionFileIndex = 0; regionFileIndex < regionFilesCount; regionFileIndex++) {
                MCAReader mcaReader = mcaReaders[regionFileIndex];
                int offset = columnFileOffsets[regionFileIndex];
                if (mcaReader == null || offset <= 0) continue;

                MCAReader.CompressedColumn compressed;
                try {
                    compressed = mcaReader.readCompressedColumn(coordinates, offset);
                } catch (Exception e) {
                    converter.logNonFatalException(e);
                    continue;
                }
                compoundTags[regionFileIndex] = mcaReader.decompressColumn(coordinates, compressed);
            }

            CompoundTag combined = combineColumnCompounds(compoundTags);
            createColumnReader(coordinates, combined).readColumn(columnConversionHandler);
        });

        return mcaReaders;
    }

    /**
     * Combine compoundTags fetched from multiple files.
     *
     * @param compoundTags the compound tags in the same order as the folders array with null when a tag is missing.
     * @return the combined compound tag.
     */
    protected CompoundTag combineColumnCompounds(CompoundTag[] compoundTags) {
        // By default, no combining is supported in older versions
        if (compoundTags.length > 1)
            throw new IllegalArgumentException("Combining compounds is unsupported at this version");
        return compoundTags[0];
    }

    /**
     * Create a new column reader.
     *
     * @param worldChunkCoords the co-ordinates of the column.
     * @param columnNBT        the NBT compound which was read for the column.
     * @return a newly created column reader.
     */
    public JavaColumnReader createColumnReader(ChunkCoordPair worldChunkCoords, CompoundTag columnNBT) {
        return new JavaColumnReader(converter, resolvers, dimension, worldChunkCoords, columnNBT);
    }
}
