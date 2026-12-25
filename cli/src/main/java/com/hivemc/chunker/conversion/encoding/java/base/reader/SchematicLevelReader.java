package com.hivemc.chunker.conversion.encoding.java.base.reader;

import com.hivemc.chunker.conversion.encoding.EncodingType;
import com.hivemc.chunker.conversion.encoding.base.Converter;
import com.hivemc.chunker.conversion.encoding.base.Version;
import com.hivemc.chunker.conversion.encoding.base.reader.LevelReader;
import com.hivemc.chunker.conversion.encoding.base.reader.RegionBatchReader;
import com.hivemc.chunker.conversion.encoding.base.writer.LevelWriter;
import com.hivemc.chunker.conversion.encoding.java.JavaDataVersion;
import com.hivemc.chunker.conversion.encoding.java.JavaEncoders;
import com.hivemc.chunker.conversion.handlers.ColumnConversionHandler;
import com.hivemc.chunker.conversion.handlers.LevelConversionHandler;
import com.hivemc.chunker.conversion.handlers.WorldConversionHandler;
import com.hivemc.chunker.conversion.intermediate.column.ChunkerColumn;
import com.hivemc.chunker.conversion.intermediate.column.biome.ChunkerBiome;
import com.hivemc.chunker.conversion.intermediate.column.biome.layout.ChunkerPaletteBasedBiomes;
import com.hivemc.chunker.conversion.intermediate.column.chunk.ChunkCoordPair;
import com.hivemc.chunker.conversion.intermediate.column.chunk.RegionCoordPair;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.ChunkerBlockIdentifier;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.Palette;
import com.hivemc.chunker.conversion.intermediate.column.chunk.palette.ShortBasedPalette;
import com.hivemc.chunker.conversion.intermediate.column.entity.HangingEntity;
import com.hivemc.chunker.conversion.intermediate.level.ChunkerLevel;
import com.hivemc.chunker.conversion.intermediate.level.ChunkerLevelSettings;
import com.hivemc.chunker.conversion.intermediate.world.ChunkerWorld;
import com.hivemc.chunker.conversion.intermediate.world.Dimension;
import com.hivemc.chunker.mapping.identifier.Identifier;
import com.hivemc.chunker.nbt.io.Reader;
import com.hivemc.chunker.nbt.tags.Tag;
import com.hivemc.chunker.nbt.tags.collection.CompoundTag;
import com.hivemc.chunker.nbt.tags.primitive.DoubleTag;
import com.hivemc.chunker.nbt.tags.primitive.IntTag;
import com.hivemc.chunker.scheduling.task.Task;
import com.hivemc.chunker.scheduling.task.TaskWeight;
import it.unimi.dsi.fastutil.ints.Int2ObjectOpenHashMap;

import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.function.Function;
import java.util.function.IntUnaryOperator;
import java.util.zip.GZIPInputStream;

/** Imports Sponge schematics into the normal world conversion pipeline. */
public final class SchematicLevelReader implements LevelReader {
    private final JavaLevelReader javaReader;
    private final String name;
    private final int width;
    private final int height;
    private final int length;
    private final PaletteData<ChunkerBlockIdentifier> blocks;
    private final PaletteData<ChunkerBiome> biomes;
    private final boolean volumetricBiomes;
    private final Map<ChunkCoordPair, List<CompoundTag>> blockEntities = new HashMap<>();
    private final Map<ChunkCoordPair, List<CompoundTag>> entities = new HashMap<>();
    private int bottomY;
    private int biomeBottomY;
    private int topY;

    public static boolean accepts(File input) {
        return !input.isDirectory() && input.getName().toLowerCase(Locale.ROOT).endsWith(".schem");
    }

    public SchematicLevelReader(File file, Converter converter) throws IOException {
        var document = readDocument(file);
        if (document == null) throw new IllegalArgumentException("Empty Sponge schematic.");
        var root = document.getCompound("Schematic", document);
        int layout = root.getInt("Version");
        if (layout != 2 && layout != 3) {
            throw new IllegalArgumentException("Expected a Sponge .schem file in format version 2 or 3.");
        }

        int dataVersion = root.getInt("DataVersion");
        if (dataVersion < JavaDataVersion.V1_13.getDataVersion()) {
            throw new IllegalArgumentException("Expected a schematic with Minecraft Java 1.13 or newer block states.");
        }
        var version = JavaDataVersion.getNearestVersion(dataVersion);
        javaReader = JavaEncoders.getNearestEncoder(version).readerConstructor()
                .construct(file.getAbsoluteFile().getParentFile(), version.getVersion(), converter);
        String filename = file.getName();
        var metadata = root.getCompound("Metadata");
        String basename = filename.substring(0, filename.length() - ".schem".length());
        name = metadata == null ? basename : metadata.getString("Name", basename);
        width = Short.toUnsignedInt(root.getShort("Width"));
        height = Short.toUnsignedInt(root.getShort("Height"));
        length = Short.toUnsignedInt(root.getShort("Length"));
        long volume = (long) width * height * length;
        if (volume == 0 || volume > Integer.MAX_VALUE || height > 384) {
            throw new IllegalArgumentException("Schematic dimensions exceed the supported world size.");
        }

        // A standalone world anchors the selection at the origin. Offset is only
        // meaningful when pasting relative to an existing location.
        boolean nested = layout == 3;
        var blockContainer = nested ? root.getCompound("Blocks") : root;
        blocks = blockContainer == null ? null : readPalette(blockContainer.getCompound("Palette"),
                blockContainer.getByteArray(nested ? "Data" : "BlockData"), (int) volume,
                state -> javaReader.resolvers.readBlockIdentifier(blockIdentifier(state)));
        var biomeContainer = nested ? root.getCompound("Biomes") : root;
        var biomeBytes = biomeContainer == null ? null : biomeContainer.getByteArray(nested ? "Data" : "BiomeData", null);
        volumetricBiomes = nested;
        biomes = biomeBytes == null ? null : readPalette(biomeContainer.getCompound(nested ? "Palette" : "BiomePalette"),
                biomeBytes, nested ? (int) volume : width * length,
                biome -> javaReader.resolvers.readBiome(qualified(biome), Dimension.OVERWORLD));

        if (blockContainer != null) {
            var entries = blockContainer.getList("BlockEntities", CompoundTag.class, null);
            if (entries != null) for (var entry : entries) {
                int[] pos = entry.getIntArray("Pos");
                if (pos.length != 3 || pos[0] < 0 || pos[0] >= width || pos[1] < 0 || pos[1] >= height
                        || pos[2] < 0 || pos[2] >= length) {
                    throw new IllegalArgumentException("Schematic block entity lies outside the selection.");
                }
                var data = payload(entry, nested);
                data.put("x", pos[0]);
                data.put("y", pos[1]);
                data.put("z", pos[2]);
                add(blockEntities, pos[0] >> 4, pos[2] >> 4, data);
            }
        }
        var entries = root.getList("Entities", CompoundTag.class, null);
        if (entries != null) for (var entry : entries) {
            var pos = entry.getList("Pos", DoubleTag.class, null);
            if (pos == null || pos.size() != 3 || !Double.isFinite(pos.get(0).getValue())
                    || !Double.isFinite(pos.get(1).getValue()) || !Double.isFinite(pos.get(2).getValue())
                    || Math.abs(pos.get(0).getValue()) >= 30_000_000 || Math.abs(pos.get(2).getValue()) >= 30_000_000) {
                throw new IllegalArgumentException("Invalid schematic entity position.");
            }
            var data = payload(entry, nested);
            data.put("Pos", pos);
            add(entities, ((int) Math.floor(pos.get(0).getValue())) >> 4,
                    ((int) Math.floor(pos.get(2).getValue())) >> 4, data);
        }
    }

    // A schematic stores every block in one array, so the limit used for chunk data does not apply.
    private static CompoundTag readDocument(File file) throws IOException {
        try (var input = new BufferedInputStream(new FileInputStream(file))) {
            input.mark(2);
            boolean gzip = input.read() == 0x1f && input.read() == 0x8b;
            input.reset();
            var data = new DataInputStream(gzip ? new BufferedInputStream(new GZIPInputStream(input)) : input);
            var document = Tag.decodeNamed(Reader.toJavaReader(data, Integer.MAX_VALUE - 8), CompoundTag.class);
            return document == null ? null : document.tag();
        }
    }

    public void configureTarget(LevelWriter writer) {
        var target = writer.getEncodingType();
        boolean extended = target == EncodingType.SETTINGS || target == EncodingType.PREVIEW
                || writer.getVersion().isGreaterThanOrEqual(1, 18, 0);
        topY = extended ? 320 : 256;
        biomeBottomY = extended ? -64 : 0;
        if (height > topY - biomeBottomY) {
            throw new IllegalArgumentException("The selected world version cannot fit a " + height + "-block-high schematic.");
        }
        bottomY = height > topY ? biomeBottomY : 0;
    }

    @Override
    public EncodingType getEncodingType() {
        return EncodingType.JAVA;
    }

    @Override
    public Version getVersion() {
        return javaReader.getVersion();
    }

    @Override
    public Set<ChunkerBiome.ChunkerVanillaBiome> getSupportedBiomes() {
        return javaReader.getSupportedBiomes();
    }

    @Override
    public void readLevel(LevelConversionHandler handler) {
        var settings = new ChunkerLevelSettings();
        var level = new ChunkerLevel(settings, null, new ArrayList<>(), null, new ArrayList<>());
        settings.LevelName = name;
        settings.GameType = 1;
        settings.CavesAndCliffs = biomeBottomY < 0;
        settings.SpawnX = width / 2;
        settings.SpawnY = Math.min(bottomY + height, topY - 1);
        settings.SpawnZ = length / 2;
        Task.asyncUnwrap("Collecting schematic level", TaskWeight.MEDIUM, handler::convertLevel, level)
                .thenConsume("Reading schematic", TaskWeight.HIGHER, this::readWorld)
                .then("Flushing level", TaskWeight.MEDIUM, handler::flushLevel);
    }

    private void readWorld(WorldConversionHandler handler) {
        if (handler == null) return;
        var dimension = Dimension.OVERWORLD;
        var converter = javaReader.converter;
        if (converter.shouldProcessDimension(dimension)) {
            var regions = new HashSet<RegionCoordPair>();
            for (int z = 0; z < length; z += 512) {
                for (int x = 0; x < width; x += 512) regions.add(new RegionCoordPair(x >> 9, z >> 9));
            }
            entities.keySet().forEach(column -> regions.add(new RegionCoordPair(column.regionX(), column.regionZ())));
            var world = new ChunkerWorld(dimension, regions);
            var ordered = RegionBatchReader.orderRegions(regions);
            handler.convertWorld(world)
                    .thenConsume("Reading schematic regions", TaskWeight.HIGHER, columns -> {
                        if (columns == null) return;
                        var reading = Task.async("Reading schematic region batches", TaskWeight.HIGHER,
                                () -> RegionBatchReader.schedule(ordered.iterator(), ordered.size(),
                                        RegionBatchReader.MAX_IN_FLIGHT_REGIONS, region -> {
                                            if (!converter.shouldProcessRegion(dimension, region)) return null;
                                            return Task.async("Reading schematic region", TaskWeight.NORMAL,
                                                            () -> readRegion(region, columns))
                                                    .then("Flushing region", TaskWeight.MEDIUM, () -> columns.flushRegion(region));
                                        }));
                        reading.then("Flushing columns", TaskWeight.MEDIUM, columns::flushColumns);
                    })
                    .then("Flushing world", TaskWeight.MEDIUM, () -> handler.flushWorld(world))
                    .then("Flushing worlds", TaskWeight.MEDIUM, handler::flushWorlds);
        } else {
            handler.flushWorlds();
        }
    }

    private void readRegion(RegionCoordPair region, ColumnConversionHandler handler) {
        var positions = new ArrayList<ChunkCoordPair>();
        for (int z = 0; z < 32; z++) {
            for (int x = 0; x < 32; x++) {
                var column = region.getChunk(x, z);
                boolean inside = column.chunkX() >= 0 && (column.chunkX() << 4) < width
                        && column.chunkZ() >= 0 && (column.chunkZ() << 4) < length;
                if ((inside || entities.containsKey(column)) &&
                        javaReader.converter.shouldProcessColumn(Dimension.OVERWORLD, column)) positions.add(column);
            }
        }
        RegionBatchReader.scheduleColumns(positions.iterator(), positions.size(),
                position -> handler.convertColumn(readColumn(position)));
    }

    private ChunkerColumn readColumn(ChunkCoordPair position) {
        var column = new ChunkerColumn(position);
        int startX = position.chunkX() << 4;
        int startZ = position.chunkZ() << 4;
        column.setBlock(startX, bottomY, startZ, ChunkerBlockIdentifier.AIR);
        if (blocks != null && startX >= 0 && startZ >= 0) {
            for (int y = 0; y < height; y++) {
                for (int z = startZ; z < Math.min(startZ + 16, length); z++) {
                    for (int x = startX; x < Math.min(startX + 16, width); x++) {
                        var block = blocks.at(x + width * (z + y * length));
                        if (!block.equals(ChunkerBlockIdentifier.AIR)) column.setBlock(x, bottomY + y, z, block);
                    }
                }
            }
        }
        if (biomes != null && javaReader.converter.shouldProcessBiomes()) {
            var sections = new ArrayList<Palette<ChunkerBiome>>();
            for (int y = biomeBottomY; y < bottomY + height; y += 16) {
                var palette = new ShortBasedPalette<ChunkerBiome>(4, 16);
                for (int dy = 0; dy < 16; dy++) {
                    int biomeY = volumetricBiomes ? Math.max(0, Math.min(height - 1, y + dy - bottomY)) : 0;
                    for (int dz = 0; dz < 16; dz++) {
                        int z = Math.max(0, Math.min(length - 1, startZ + dz));
                        for (int dx = 0; dx < 16; dx++) {
                            int x = Math.max(0, Math.min(width - 1, startX + dx));
                            palette.set(dx, dy, dz, biomes.at(x + width * (z + biomeY * length)));
                        }
                    }
                }
                sections.add(palette);
            }
            column.setBiomes(new ChunkerPaletteBasedBiomes(sections));
        }

        var converter = javaReader.converter;
        var resolvers = javaReader.resolvers;
        if (converter.shouldProcessBlockEntities()) for (var data : blockEntities.getOrDefault(position, List.of())) {
            resolvers.blockEntityResolver().to(data).ifPresentOrElse(blockEntity -> {
                blockEntity.setY(blockEntity.getY() + bottomY);
                column.getBlockEntities().add(blockEntity);
            }, () -> converter.logMissingMapping(Converter.MissingMappingType.BLOCK_ENTITY, data.getString("id")));
        }
        if (converter.shouldProcessEntities()) for (var data : entities.getOrDefault(position, List.of())) {
            resolvers.entityResolver().to(data).ifPresentOrElse(entity -> {
                entity.setPositionY(entity.getPositionY() + bottomY);
                if (entity instanceof HangingEntity hanging) hanging.setTileY(hanging.getTileY() + bottomY);
                column.getEntities().add(entity);
            }, () -> converter.logMissingMapping(Converter.MissingMappingType.ENTITY, data.getString("id")));
        }
        return new JavaColumnReader(converter, resolvers, Dimension.OVERWORLD, position, null).postProcess(column);
    }

    private static void add(Map<ChunkCoordPair, List<CompoundTag>> columns, int x, int z, CompoundTag data) {
        columns.computeIfAbsent(new ChunkCoordPair(x, z), ignored -> new ArrayList<>()).add(data);
    }

    private static CompoundTag payload(CompoundTag entry, boolean nested) {
        var data = nested ? entry.getCompound("Data", new CompoundTag(4)) : entry;
        var result = new CompoundTag(data.size() + 4);
        data.forEach(tag -> result.put(tag.getKey(), tag.getValue()));
        result.remove("Id");
        result.put("id", qualified(entry.getString("Id")));
        return result;
    }

    private static String qualified(String name) {
        if (name.isBlank()) throw new IllegalArgumentException("Empty schematic identifier.");
        return name.contains(":") ? name : "minecraft:" + name;
    }

    private static Identifier blockIdentifier(String state) {
        int start = state.indexOf('[');
        if (start < 0) return new Identifier(qualified(state));
        if (!state.endsWith("]")) throw new IllegalArgumentException("Invalid schematic block state: " + state);
        var properties = new LinkedHashMap<String, Object>();
        for (String property : state.substring(start + 1, state.length() - 1).split(",", -1)) {
            int equals = property.indexOf('=');
            if (equals < 1 || equals == property.length() - 1 ||
                    properties.putIfAbsent(property.substring(0, equals), property.substring(equals + 1)) != null) {
                throw new IllegalArgumentException("Invalid schematic block state: " + state);
            }
        }
        return Identifier.fromBoxed(qualified(state.substring(0, start)), properties);
    }

    private static <T> PaletteData<T> readPalette(CompoundTag palette, byte[] bytes, int count,
                                                   Function<String, T> resolve) {
        if (palette == null || bytes.length < count) throw new IllegalArgumentException("Missing or truncated schematic palette data.");
        var entries = new Int2ObjectOpenHashMap<T>(palette.size());
        for (var entry : palette) {
            if (!(entry.getValue() instanceof IntTag index) || index.getValue() < 0 ||
                    entries.putIfAbsent(index.getValue(), resolve.apply(entry.getKey())) != null) {
                throw new IllegalArgumentException("Invalid or duplicate schematic palette index.");
            }
        }

        if (bytes.length == count) {
            for (byte value : bytes) if (value < 0 || !entries.containsKey((int) value)) {
                throw new IllegalArgumentException("Invalid schematic palette index.");
            }
            return new PaletteData<>(entries, index -> bytes[index]);
        }
        int[] indices = new int[count];
        int offset = 0;
        for (int i = 0; i < count; i++) {
            int value = 0;
            int shift = 0;
            int next;
            do {
                if (offset >= bytes.length || shift > 28) throw new IllegalArgumentException("Invalid schematic palette VarInt.");
                next = Byte.toUnsignedInt(bytes[offset++]);
                if (shift == 28 && next > 7) throw new IllegalArgumentException("Schematic palette index exceeds an integer.");
                value |= (next & 127) << shift;
                shift += 7;
            } while ((next & 128) != 0);
            if (!entries.containsKey(value)) throw new IllegalArgumentException("Unknown schematic palette index.");
            indices[i] = value;
        }
        if (offset != bytes.length) throw new IllegalArgumentException("Trailing schematic palette data.");
        return new PaletteData<>(entries, index -> indices[index]);
    }

    private record PaletteData<T>(Int2ObjectOpenHashMap<T> entries, IntUnaryOperator indices) {
        T at(int index) {
            return entries.get(indices.applyAsInt(index));
        }
    }
}
