import com.google.gson.JsonObject;
import com.google.gson.JsonParser;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.biome.BedrockBiomeIDResolver;
import com.hivemc.chunker.conversion.encoding.base.resolver.identifier.ChunkerBlockIdentifierResolver.InputStateGrouping;
import com.hivemc.chunker.conversion.encoding.base.resolver.identifier.state.StateMapping;
import com.hivemc.chunker.conversion.encoding.base.resolver.identifier.state.StateMappingGroup;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.identifier.BedrockBlockIdentifierResolver;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.identifier.legacy.BedrockLegacyBlockIdentifierResolver;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.ChunkerBlockType;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.BlockState;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.BlockStateValue;
import com.hivemc.chunker.mapping.identifier.states.StateValue;
import com.hivemc.chunker.nbt.TagType;
import com.hivemc.chunker.nbt.tags.collection.ListTag;
import com.hivemc.chunker.conversion.WorldConverter;
import com.hivemc.chunker.conversion.encoding.base.Converter;
import com.hivemc.chunker.conversion.encoding.base.resolver.blockentity.BlockEntityResolver;
import com.hivemc.chunker.conversion.encoding.base.resolver.entity.EntityResolver;
import com.hivemc.chunker.conversion.encoding.bedrock.BedrockDataVersion;
import com.hivemc.chunker.conversion.encoding.bedrock.BedrockEncoders;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.BedrockResolvers;
import com.hivemc.chunker.conversion.encoding.bedrock.util.LevelDBChunkType;
import com.hivemc.chunker.conversion.encoding.bedrock.util.LevelDBKey;
import com.hivemc.chunker.conversion.encoding.java.JavaDataVersion;
import com.hivemc.chunker.conversion.encoding.java.JavaEncoders;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.blockentity.handlers.BedrockFlowerPotBlockEntityHandler;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.JavaResolvers;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.identifier.legacy.JavaLegacyBlockIDResolver;
import com.hivemc.chunker.conversion.encoding.java.v1_18.reader.ChunkReader;
import com.hivemc.chunker.conversion.intermediate.column.ChunkerColumn;
import com.hivemc.chunker.conversion.intermediate.column.biome.ChunkerBiome;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.vanilla.VanillaBlockStates;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.ChunkerVanillaBlockType;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.ChunkerVanillaBlockGroups;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.vanilla.types.Bool;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.vanilla.types.FacingDirection;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.vanilla.types.Note;
import com.hivemc.chunker.conversion.intermediate.column.chunk.ChunkCoordPair;
import com.hivemc.chunker.conversion.intermediate.column.chunk.ChunkerChunk;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.ChunkerBlockIdentifier;
import com.hivemc.chunker.conversion.intermediate.world.Dimension;
import com.hivemc.chunker.mapping.identifier.Identifier;
import com.hivemc.chunker.nbt.tags.Tag;
import com.hivemc.chunker.nbt.tags.collection.CompoundTag;
import com.hivemc.chunker.util.LegacyIdentifier;

import java.io.BufferedOutputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.lang.reflect.Proxy;
import org.iq80.leveldb.DB;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashMap;
import java.util.IdentityHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeMap;
import java.util.UUID;
import java.util.stream.Collectors;
import java.util.zip.DeflaterOutputStream;

/** Build-time terrain tables and a test oracle for the C++ encoder. */
public class TerrainReference {
    private static String missingBlock;
    private static final Converter CONVERTER = new WorldConverter(UUID.randomUUID()) {
        @Override
        public void logMissingMapping(MissingMappingType type, String identifier) {
            if (type == MissingMappingType.BLOCK) missingBlock = identifier;
        }
    };
    private static JavaResolvers javaResolvers;
    private static BedrockResolvers bedrockResolvers;

    public static void main(String[] args) throws Exception {
        int javaVersion = args.length > 3 ? Integer.parseInt(args[3]) : 3337;
        int protocol = args.length > 4 ? Integer.parseInt(args[4]) : 671;
        var source = JavaDataVersion.getNearestVersion(javaVersion);
        var target = switch (protocol) {
            case 11400 -> BedrockDataVersion.V1_14_0;
            case 11420 -> BedrockDataVersion.V1_14_20;
            case 11620 -> BedrockDataVersion.V1_16_20;
            default -> {
                var version = BedrockDataVersion.getNearestProtocol(protocol);
                if (version.getProtocolVersion() != protocol) throw new IllegalArgumentException("Expected an exact Bedrock target");
                yield version;
            }
        };
        if (source.getDataVersion() != javaVersion) throw new IllegalArgumentException("Expected an exact Java DataVersion");
        javaResolvers = JavaEncoders.getNearestEncoder(source).readerConstructor()
                .construct(Path.of(".").toFile(), source.getVersion(), CONVERTER).buildResolvers(CONVERTER).build();
        bedrockResolvers = BedrockEncoders.getNearestEncoder(target).writerConstructor()
                .construct(Path.of(".").toFile(), target.getVersion(), CONVERTER).buildResolvers(CONVERTER).build();
        try (DataOutputStream output = new DataOutputStream(
                new BufferedOutputStream(Files.newOutputStream(Path.of(args[2]))))) {
            switch (args[0]) {
                case "mappings" -> writeMappings(Path.of(args[1]), output, protocol,
                        args.length > 5 ? Path.of(args[5]) : null);
                case "records" -> writeRecords(Path.of(args[1]), output);
                default -> throw new IllegalArgumentException("Expected mappings or records");
            }
        }
    }

    private static void writeMappings(Path report, DataOutputStream output, int target, Path stateRules) throws IOException, ReflectiveOperationException {
        Map<String, ChunkerBlockIdentifier> states = new TreeMap<>();
        if (javaResolvers.dataVersion().getDataVersion() < 1519) {
            addNumericBlockMappings(states, report);
        } else {
            addNamedBlockMappings(states, report, javaResolvers, false);
        }

        states.put("#air-fallback", ChunkerBlockIdentifier.AIR);
        states.put("#stone-placeholder", new ChunkerBlockIdentifier(ChunkerVanillaBlockType.STONE));

        for (byte direction = 0; direction < 6; direction++) {
            for (int flags = 0; flags < 4; flags++) {
                var block = new ChunkerBlockIdentifier(ChunkerVanillaBlockType.ITEM_FRAME_BEDROCK,
                        Map.of(VanillaBlockStates.FACING_ALL, FacingDirection.from3DByte(direction),
                               VanillaBlockStates.BEDROCK_FRAME_PHOTO_BIT, Bool.FALSE,
                               VanillaBlockStates.BEDROCK_FRAME_MAP_BIT, Bool.FALSE,
                               VanillaBlockStates.LIT, (flags & 2) != 0 ? Bool.TRUE : Bool.FALSE,
                               VanillaBlockStates.WATERLOGGED, (flags & 1) != 0 ? Bool.TRUE : Bool.FALSE));
                states.put("#frame/" + direction + "/" + flags, block);
            }
        }

        var sourceTiles = generatorTypes(BlockEntityResolver.class, javaResolvers.blockEntityResolver(),
                "generateBeforeProcessBlockEntityHandlers");
        var targetTiles = generatorTypes(BlockEntityResolver.class, bedrockResolvers.blockEntityResolver(),
                "generateBeforeWriteBlockEntityHandlers");
        var sourceActors = generatorTypes(EntityResolver.class, javaResolvers.entityResolver(),
                "generateBeforeProcessEntityHandlers");
        var targetActors = generatorTypes(EntityResolver.class, bedrockResolvers.entityResolver(),
                "generateBeforeWriteEntityHandlers");
        var probePosition = new ChunkCoordPair(0, 0);
        var probeReader = new BiomeReader(probePosition, new CompoundTag(0));
        var probeWriter = new BiomeWriter(output);
        Map<ChunkerBlockIdentifier, GeneratedTile> generated = new HashMap<>();

        boolean numericRemappings = javaResolvers.dataVersion().getDataVersion() < 1519;
        output.writeInt(0x46434238); // FCB8: diagnostics attached to generated block entity templates
        output.writeInt(javaResolvers.dataVersion().getDataVersion());
        output.writeInt(target);
        output.writeInt(states.size());
        Map<ChunkerBlockIdentifier, Integer> identities = new HashMap<>();
        var statelessTargets = new TreeMap<String, Boolean>();
        var diagnostics = new TreeMap<Integer, String>();
        for (var entry : states.entrySet()) {
            writeSizedBytes(output, entry.getKey().getBytes(StandardCharsets.UTF_8));
            var block = entry.getValue();
            int identity = identities.computeIfAbsent(block, ignored -> identities.size());
            output.writeInt(identity);
            missingBlock = null;
            var bedrock = bedrockResolvers.writeBlock(block);
            if (missingBlock != null) diagnostics.putIfAbsent(identity, missingBlock);
            if (target >= 388) {
                var name = bedrock.compoundTag().getString("name");
                statelessTargets.computeIfAbsent(name, key -> {
                    var decoded = bedrockResolvers.readBlockIdentifier(new Identifier(key));
                    return decoded.getType().getStates().stream().allMatch(state -> state == VanillaBlockStates.WATERLOGGED)
                            && bedrockResolvers.writeBlockIdentifier(decoded, false)
                                    .map(encoded -> encoded.getIdentifier().equals(key) &&
                                            encoded.getStates().keySet().equals(Set.of("waterlogged")))
                                    .orElse(false);
                });
            }
            int flags = (bedrock.waterlogged() ? 1 : 0) | (block.isAir() ? 2 : 0)
                    | (block.getType().getStates().contains(VanillaBlockStates.SLAB_TYPE) ? 4 : 0);
            var type = block.getType();
            if (javaResolvers.dataVersion().getDataVersion() < 1519) {
                if (type.isAllFacesSolid()) flags |= 64;
                if (ChunkerVanillaBlockGroups.REDSTONE_CONNECTABLE.contains(type)) flags |= 128;
            }
            GeneratedTile tile = null;
            if (sourceActors.contains(type) || targetActors.contains(type)) {
                flags |= 32;
            } else if (sourceTiles.contains(type) || targetTiles.contains(type)) {
                tile = generated.computeIfAbsent(block, key -> generatedTile(key, probePosition, probeReader, probeWriter));
                flags |= tile.flags();
            }
            output.writeByte(flags);
            writeSizedBytes(output, Tag.writeBedrockNBT(bedrock.compoundTag()));
            if (tile != null && tile.document() != null) {
                writeSizedBytes(output, tile.document());
                writeSizedBytes(output, tile.diagnostic() == null ? new byte[0]
                        : tile.diagnostic().getBytes(StandardCharsets.UTF_8));
            }
        }

        Map<String, ChunkerBiome> biomes = new TreeMap<>();
        var biomeNames = javaResolvers.biomeNameResolver();
        for (ChunkerBiome biome : biomeNames.getSupportedBiomes()) {
            String name = biomeNames.from(biome).orElseThrow();
            biomes.put(name, javaResolvers.readBiome(name, Dimension.OVERWORLD));
        }
        var ids = javaResolvers.biomeIdResolver();
        for (int id = 0; id <= 255; id++) {
            if (ids.to(id).isEmpty()) continue;
            for (Dimension dimension : List.of(Dimension.OVERWORLD, Dimension.NETHER, Dimension.THE_END)) {
                biomes.put("#biome/" + dimension.getBedrockID() + "/" + id, javaResolvers.readBiome(id, dimension));
            }
        }
        var aliases = new TreeMap<String, ChunkerBiome.ChunkerVanillaBiome>();
        for (var biome : ChunkerBiome.ChunkerVanillaBiome.values()) {
            for (var identifier : List.of(biome.getJavaIdentifier(), biome.getBedrockIdentifier())) {
                identifier.ifPresent(name -> aliases.put("#vanilla/" + name,
                        ChunkerBiome.ChunkerVanillaBiome.find(name).orElseThrow()));
            }
        }
        output.writeInt(biomes.size() + aliases.size());
        for (var entry : biomes.entrySet()) {
            writeSizedBytes(output, entry.getKey().getBytes(StandardCharsets.UTF_8));
            var biome = (ChunkerBiome.ChunkerVanillaBiome) entry.getValue();
            output.writeInt(biome.ordinal());
            output.writeInt(bedrockResolvers.writeBiomeID(biome, Dimension.OVERWORLD));
            output.writeInt(bedrockResolvers.writeBiomeID(biome, Dimension.NETHER));
            output.writeInt(bedrockResolvers.writeBiomeID(biome, Dimension.THE_END));
        }
        var targetIds = new BedrockBiomeIDResolver(bedrockResolvers.dataVersion().getVersion(), false);
        for (var entry : aliases.entrySet()) {
            writeSizedBytes(output, entry.getKey().getBytes(StandardCharsets.UTF_8));
            var biome = entry.getValue();
            int id = targetIds.from(biome).orElse(-1);
            output.writeInt(biome.ordinal());
            output.writeInt(id);
            output.writeInt(id);
            output.writeInt(id);
        }
        output.writeInt((int) statelessTargets.values().stream().filter(Boolean::booleanValue).count());
        for (var entry : statelessTargets.entrySet()) {
            if (entry.getValue()) writeSizedBytes(output, entry.getKey().getBytes(StandardCharsets.UTF_8));
        }
        if (numericRemappings) {
            var resolver = new JavaLegacyBlockIDResolver(javaResolvers.dataVersion().getVersion());
            var names = new TreeMap<Integer, String>();
            for (int id = 0; id < 4096; id++) {
                var name = resolver.to(id);
                if (name.isPresent()) names.put(id, name.get());
            }
            output.writeInt(names.size());
            for (var entry : names.entrySet()) {
                output.writeShort(entry.getKey());
                writeSizedBytes(output, entry.getValue().getBytes(StandardCharsets.UTF_8));
            }
        }
        output.writeInt(diagnostics.size());
        for (var entry : diagnostics.entrySet()) {
            output.writeInt(entry.getKey());
            writeSizedBytes(output, entry.getValue().getBytes(StandardCharsets.UTF_8));
        }
        if (stateRules != null) {
            new StateRules().write(stateRules, identities, target);
        }
    }

    static CompoundTag itemBlockStates(ChunkerBlockIdentifier block) {
        return StateRules.states(block.getPresentStates());
    }

    /** The build-time form of Chunker's registered Bedrock block rules. */
    private static final class StateRules extends BedrockBlockIdentifierResolver {
        private static final Map<BlockState<?>, String> CANONICAL_KEYS = canonicalKeys();
        private final Map<StateMappingGroup, Integer> groupIds = new IdentityHashMap<>();
        private final ListTag<CompoundTag, Map<String, Tag<?>>> groups = compoundList();

        private StateRules() {
            super(CONVERTER, bedrockResolvers.dataVersion().getVersion(), false, true);
        }

        private static Map<BlockState<?>, String> canonicalKeys() {
            var keys = new HashMap<BlockState<?>, String>();
            var fields = VanillaBlockStates.class.getFields();
            Arrays.sort(fields, Comparator.comparing(java.lang.reflect.Field::getName));
            try {
                for (var field : fields) {
                    if (field.get(null) instanceof BlockState<?> state) keys.putIfAbsent(state, field.getName());
                }
            } catch (IllegalAccessException error) {
                throw new IllegalStateException("Cannot read canonical block state definitions", error);
            }
            return keys;
        }

        private static ListTag<CompoundTag, Map<String, Tag<?>>> compoundList() {
            return new ListTag<>(TagType.COMPOUND, 16);
        }

        private static String key(Object state) {
            if (state instanceof String name) return name;
            var key = CANONICAL_KEYS.get(state);
            if (key == null) throw new IllegalArgumentException("Unregistered canonical state " + state);
            return key;
        }

        private static int value(BlockState<?> state, Object value) {
            var values = state.getValues();
            for (int i = 0; i < values.length; i++) {
                if (values[i].equals(value)) return i;
            }
            throw new IllegalArgumentException("Invalid value " + value + " for " + state);
        }

        private static void put(CompoundTag target, Object key, Object stateValue) {
            if (key instanceof BlockState<?> state) {
                target.put(key(state), value(state, stateValue));
            } else {
                target.put(key(key), StateValue.fromBoxed(stateValue).toNBT());
            }
        }

        private static CompoundTag states(Map<?, ?> values) {
            var result = new CompoundTag(values.size());
            values.forEach((key, state) -> put(result, key, state));
            return result;
        }

        private static CompoundTag states(List<?> keys, List<?> values) {
            var result = new CompoundTag(keys.size());
            for (int i = 0; i < keys.size(); i++) put(result, keys.get(i), values.get(i));
            return result;
        }

        private <T> T property(StateMappingGroup group, String name) throws ReflectiveOperationException {
            var field = StateMappingGroup.class.getDeclaredField(name);
            field.setAccessible(true);
            @SuppressWarnings("unchecked")
            T result = (T) field.get(group);
            return result;
        }

        private CompoundTag transfers(List<StateMapping<?, ?>> mappings, Map<?, ?> defaults, boolean writing) {
            var result = new CompoundTag(2);
            var transfers = compoundList();
            for (var mapping : mappings) {
                var in = writing ? mapping.getOutputBlockStates() : mapping.getInputStateNames();
                var out = writing ? mapping.getInputStateNames() : mapping.getOutputBlockStates();
                var type = mapping.getTypeMapping();
                var values = writing ? type.getOutputToInput() : type.getInputToOutput();
                var fallback = writing ? type.getDefaultInput() : type.getDefaultOutput();
                boolean canDefault = !defaults.keySet().containsAll(out);
                var transfer = new CompoundTag(3);
                transfer.put("allowDefaults", (byte) (canDefault && fallback == null ? 1 : 0));
                if (canDefault && fallback != null) transfer.put("fallback", states(out, fallback));
                var rows = compoundList();
                for (var row : values.entrySet()) {
                    var entry = new CompoundTag(2);
                    entry.put("when", states(in, row.getKey()));
                    entry.put("set", states(out, row.getValue()));
                    rows.add(entry);
                }
                transfer.put("rows", rows);
                transfers.add(transfer);
            }
            result.put("apply", transfers);
            result.put("defaults", states(defaults));
            return result;
        }

        private int group(StateMappingGroup mapping) throws ReflectiveOperationException {
            var index = groupIds.get(mapping);
            if (index != null) return index;
            List<StateMapping<?, ?>> states = property(mapping, "states");
            var entry = new CompoundTag(2);
            entry.put("read", transfers(states, property(mapping, "defaultOutputs"), false));
            entry.put("write", transfers(states, property(mapping, "defaultInputs"), true));
            int next = groups.size();
            groups.add(entry);
            groupIds.put(mapping, next);
            return next;
        }

        private <I, IK extends Comparable<? super IK>, IV, O, OK, OV> CompoundTag rules(
                Map<I, InputStateGrouping<IK, IV, O, OK, OV>> byIdentifier) throws ReflectiveOperationException {
            var result = new CompoundTag(byIdentifier.size());
            for (var input : byIdentifier.entrySet()) {
                var rules = compoundList();
                for (var ruleGroup : input.getValue().getGroups().entrySet()) {
                    var keys = new ArrayList<>(ruleGroup.getKey());
                    for (var rule : ruleGroup.getValue().entrySet()) {
                        var output = rule.getValue();
                        var entry = new CompoundTag(4);
                        entry.put("when", states(keys, rule.getKey()));
                        entry.put("target", identifier(output.getIdentifier()));
                        entry.put("set", states(output.getOutputs()));
                        if (output.getGroup() != null) entry.put("group", group(output.getGroup()));
                        rules.add(entry);
                    }
                }
                var entry = new CompoundTag(3);
                entry.put("rules", rules);
                if (input.getKey() instanceof ChunkerBlockType type) {
                    var defaults = new CompoundTag(type.getStates().size());
                    for (var state : type.getStates()) {
                        put(defaults, state, state.getDefault());
                    }
                    entry.put("defaults", defaults);
                }
                entry.put("allowDefaults", (byte) (input.getValue().isDefaultsAllowed() ? 1 : 0));
                result.put(identifier(input.getKey()), entry);
            }
            return result;
        }

        private static String identifier(Object value) {
            return value instanceof ChunkerVanillaBlockType type ? type.name() : (String) value;
        }

        private static final class LegacyRules extends BedrockLegacyBlockIdentifierResolver {
            private LegacyRules() {
                super(CONVERTER, bedrockResolvers.dataVersion().getVersion(), false, true);
            }

            private CompoundTag export(StateRules exporter) throws ReflectiveOperationException {
                return exporter.resolverRules(inputToChunker, chunkerToInput, extraStateMappingGroup);
            }
        }

        private CompoundTag resolverRules(
                Map<String, InputStateGrouping<String, Object, ChunkerBlockType, BlockState<?>, BlockStateValue>> read,
                Map<ChunkerBlockType, InputStateGrouping<BlockState<?>, BlockStateValue, String, String, Object>> write,
                StateMappingGroup extra) throws ReflectiveOperationException {
            var result = new CompoundTag(3);
            result.put("read", rules(read));
            result.put("write", rules(write));
            if (extra != null) result.put("extra", group(extra));
            return result;
        }

        private void write(Path path, Map<ChunkerBlockIdentifier, Integer> identities, int target)
                throws IOException, ReflectiveOperationException {
            var data = new CompoundTag(7);
            data.put("javaVersion", javaResolvers.dataVersion().getDataVersion());
            data.put("bedrockVersion", target);
            resolverRules(inputToChunker, chunkerToInput, extraStateMappingGroup).getValue().forEach(data::put);
            if (target < 388) data.put("legacyTerrain", new LegacyRules().export(this));
            data.put("groups", groups);
            var ordered = new ChunkerBlockIdentifier[identities.size()];
            identities.forEach((block, index) -> ordered[index] = block);
            var source = compoundList();
            for (var block : ordered) source.add(states(block.getPresentStates()));
            data.put("source", source);
            try (var output = new DeflaterOutputStream(Files.newOutputStream(path))) {
                output.write(Tag.writeBedrockNBT(data));
            }
        }
    }

    private static void addNamedBlockMappings(Map<String, ChunkerBlockIdentifier> states, Path report,
                                              JavaResolvers resolver, boolean legacyTransforms) throws IOException {
        JsonObject blocks;
        try (var reader = Files.newBufferedReader(report, StandardCharsets.UTF_8)) {
            blocks = JsonParser.parseReader(reader).getAsJsonObject();
        }
        for (var entry : blocks.entrySet()) {
            String name = entry.getKey();
            if (legacyTransforms && !name.endsWith("_door") && !name.endsWith("_wall")
                    && !name.endsWith("_fence") && !name.endsWith("_pane") && !name.endsWith("_stairs")
                    && !name.endsWith("_banner") && !name.endsWith("_bed") && !name.endsWith("_skull")
                    && !name.endsWith("_head") && !name.equals("minecraft:iron_bars")
                    && !name.equals("minecraft:chest") && !name.equals("minecraft:trapped_chest")
                    && !List.of("minecraft:sunflower", "minecraft:lilac", "minecraft:tall_grass",
                            "minecraft:large_fern", "minecraft:rose_bush", "minecraft:peony",
                            "minecraft:grass_block", "minecraft:podzol", "minecraft:mycelium",
                            "minecraft:chorus_plant", "minecraft:redstone_wire").contains(name)) continue;
            states.put(name, resolve(resolver, name, Map.of()));
            for (var state : entry.getValue().getAsJsonObject().getAsJsonArray("states")) {
                var properties = state.getAsJsonObject().getAsJsonObject("properties");
                if (properties == null || properties.isEmpty()) continue;
                Map<String, String> sorted = new TreeMap<>();
                properties.entrySet().forEach(property -> sorted.put(property.getKey(), property.getValue().getAsString()));
                var suffix = sorted.entrySet().stream()
                        .map(property -> property.getKey() + "=" + property.getValue())
                        .collect(Collectors.joining(",", "[", "]"));
                states.put(name + suffix, resolve(resolver, name, sorted));
            }
        }
    }

    private static void addNumericBlockMappings(Map<String, ChunkerBlockIdentifier> states,
                                                Path transformationReport) throws IOException {
        var modernVersion = JavaDataVersion.getNearestVersion(3337);
        var modern = JavaEncoders.getNearestEncoder(modernVersion).readerConstructor()
                .construct(Path.of(".").toFile(), modernVersion.getVersion(), CONVERTER).buildResolvers(CONVERTER).build();
        addNamedBlockMappings(states, transformationReport, modern, true);
        var air = ChunkerBlockIdentifier.AIR;
        states.put("minecraft:air", air);
        states.put("minecraft:water[level=0]", javaResolvers.readBlock(new LegacyIdentifier(9, (byte) 0)));
        for (int id = 0; id < 4096; id++) {
            for (byte data = 0; data < 16; data++) {
                var block = javaResolvers.readBlock(new LegacyIdentifier(id, data));
                if (block.isAir()) continue;
                var state = modern.writeBlock(block);
                var name = state.getString("Name", "minecraft:air");
                var properties = state.getCompound("Properties");
                if (properties != null && !properties.getValue().isEmpty()) {
                    var sorted = new TreeMap<>(properties.getValue());
                    var statesText = sorted.keySet().stream()
                            .map(key -> key + "=" + properties.getString(key)).collect(Collectors.joining(","));
                    name += "[" + statesText + "]";
                }
                states.put("#block/" + (id * 16 + data) + "/" + name, block);
            }
        }
        BedrockFlowerPotBlockEntityHandler.POTTED_TO_PLANT.forEach((potted, plant) ->
                javaResolvers.writeBlockIdentifier(new ChunkerBlockIdentifier(plant), false).ifPresent(identifier -> {
                    var name = "#pot/" + identifier.getIdentifier() + "/" + identifier.getDataValue().orElse(0);
                    states.put(name, new ChunkerBlockIdentifier(potted, Map.of(VanillaBlockStates.WATERLOGGED, Bool.FALSE)));
                }));
        for (var note : Note.values()) {
            var block = javaResolvers.readBlock(new LegacyIdentifier(25, (byte) 0))
                    .copyWith(VanillaBlockStates.NOTE, note);
            states.put("#note/" + note.ordinal(), block);
        }

    }

    private static Set<?> generatorTypes(Class<?> resolverType, Object resolver, String fieldName)
            throws ReflectiveOperationException {
        var field = resolverType.getDeclaredField(fieldName);
        field.setAccessible(true);
        return ((Map<?, ?>) field.get(resolver)).keySet();
    }

    private record GeneratedTile(int flags, byte[] document, String diagnostic) {
        private GeneratedTile(int flags) {
            this(flags, null, null);
        }
    }

    private static GeneratedTile generatedTile(ChunkerBlockIdentifier block, ChunkCoordPair position,
                                               BiomeReader reader, BiomeWriter writer) {
        // Only single-block generators with state-derived data can be served by a coordinate template.
        // Keep new generator types gated until their handlers have been checked.
        var type = block.getType();
        if (!(type instanceof ChunkerVanillaBlockType vanilla)
                || !(vanilla.name().endsWith("_BED") || vanilla.name().endsWith("CAULDRON")
                || vanilla.name().startsWith("POTTED_") || switch (vanilla) {
                    case PISTON, STICKY_PISTON, FLOWER_POT, NOTE_BLOCK, SPORE_BLOSSOM, LODESTONE -> true;
                    default -> false;
                })) {
            return new GeneratedTile(32);
        }
        var column = new ChunkerColumn(position);
        column.setBlock(8, 8, 8, block);
        reader.postProcess(column);
        boolean fromSource = !column.getBlockEntities().isEmpty();
        writer.preProcessColumn(column);
        if (!column.getBlock(8, 8, 8).equals(block) || !column.getEntities().isEmpty()) {
            return new GeneratedTile(32);
        }
        if (column.getBlockEntities().isEmpty()) return new GeneratedTile(0);
        if (column.getBlockEntities().size() != 1) return new GeneratedTile(32);
        var tile = column.getBlockEntities().get(0);
        if (tile.getX() != 8 || tile.getY() != 8 || tile.getZ() != 8) return new GeneratedTile(32);
        missingBlock = null;
        var document = bedrockResolvers.blockEntityResolver().from(tile);
        if (document.isEmpty()) return new GeneratedTile(32);
        try {
            return new GeneratedTile(fromSource ? 8 : 16, Tag.writeBedrockNBT(document.get()), missingBlock);
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        }
    }

    private static ChunkerBlockIdentifier resolve(JavaResolvers resolver, String name, Map<String, String> properties) {
        CompoundTag tag = new CompoundTag(2);
        tag.put("Name", name);
        if (!properties.isEmpty()) {
            CompoundTag states = new CompoundTag(properties.size());
            properties.forEach(states::put);
            tag.put("Properties", states);
        }
        return resolver.readBlock(tag);
    }

    private static void writeSizedBytes(DataOutputStream output, byte[] bytes) throws IOException {
        if (bytes.length > 65535) throw new IOException("Mapping field is too long");
        output.writeShort(bytes.length);
        output.write(bytes);
    }

    private static void writeRecords(Path chunks, DataOutputStream output) throws Exception {
        try (var inputs = Files.list(chunks)) {
            for (Path chunkPath : inputs.sorted().toList()) {
                var nbt = Tag.readUncompressedJavaNBT(Files.readAllBytes(chunkPath));
                var coords = chunkPath.getFileName().toString().split("\\.");
                var position = new ChunkCoordPair(Integer.parseInt(coords[0]), Integer.parseInt(coords[1]));
                var column = new ChunkerColumn(position);
                for (CompoundTag section : nbt.getList("sections", CompoundTag.class, null)) {
                    var chunk = new ChunkerChunk(section.getByte("Y"));
                    new SectionReader(column, chunk).readSection(section);
                    chunk.setPalette(chunk.getPalette().compact(ChunkerBlockIdentifier.AIR));
                    column.getChunks().put(chunk.getY(), chunk);
                    new RecordWriter(column, output).writeBlockPalette(chunk);
                }
                new BiomeReader(position, nbt).readBiomes(column);
                new BiomeWriter(output).writeHeightMapBiomes(column);
            }
        }
    }

    private static final class SectionReader extends ChunkReader {
        private SectionReader(ChunkerColumn column, ChunkerChunk chunk) {
            super(CONVERTER, javaResolvers, column, chunk);
        }

        private void readSection(CompoundTag section) {
            readPalette(section);
            readLighting(section);
        }
    }

    private static final class RecordWriter
            extends com.hivemc.chunker.conversion.encoding.bedrock.v1_20_60.writer.ChunkWriter {
        private final DataOutputStream output;
        private final ChunkerColumn column;

        private RecordWriter(ChunkerColumn column, DataOutputStream output) {
            super(CONVERTER, bedrockResolvers, null, Dimension.OVERWORLD, column);
            this.output = output;
            this.column = column;
        }

        @Override
        public void writeBlockPalette(ChunkerChunk chunk) throws Exception {
            super.writeBlockPalette(chunk);
        }

        @Override
        protected void writeChunkBytes(ChunkerChunk chunk, byte[] bytes) {
            byte[] key = LevelDBKey.key(Dimension.OVERWORLD, column.getPosition(), chunk.getY(),
                    LevelDBChunkType.SUB_CHUNK_PREFIX);
            writeRecord(output, key, bytes);
        }
    }

    private static void writeRecord(DataOutputStream output, byte[] key, byte[] bytes) {
        try {
            output.writeInt(Integer.reverseBytes(bytes.length));
            output.writeByte(key.length);
            output.write(key);
            output.write(bytes);
        } catch (IOException e) {
            throw new UncheckedIOException(e);
        }
    }

    private static final class BiomeReader
            extends com.hivemc.chunker.conversion.encoding.java.v1_18.reader.ColumnReader {
        private BiomeReader(ChunkCoordPair position, CompoundTag nbt) {
            super(CONVERTER, javaResolvers, Dimension.OVERWORLD, position, nbt);
        }

        @Override
        public void readBiomes(ChunkerColumn column) {
            super.readBiomes(column);
        }

        @Override
        protected ChunkerColumn postProcess(ChunkerColumn column) {
            return super.postProcess(column);
        }
    }

    private static final class BiomeWriter
            extends com.hivemc.chunker.conversion.encoding.bedrock.v1_20_60.writer.ColumnWriter {
        private BiomeWriter(DataOutputStream output) {
            super(null, CONVERTER, bedrockResolvers, captureWrites(output), Dimension.OVERWORLD);
        }

        @Override
        public void writeHeightMapBiomes(ChunkerColumn column) throws Exception {
            super.writeHeightMapBiomes(column);
        }

        @Override
        protected void preProcessColumn(ChunkerColumn column) {
            super.preProcessColumn(column);
        }

        private static DB captureWrites(DataOutputStream output) {
            return (DB) Proxy.newProxyInstance(DB.class.getClassLoader(), new Class<?>[]{DB.class},
                    (proxy, method, parameters) -> {
                        if (!method.getName().equals("put") || parameters.length != 2) {
                            throw new UnsupportedOperationException(method.getName());
                        }
                        writeRecord(output, (byte[]) parameters[0], (byte[]) parameters[1]);
                        return null;
                    });
        }
    }
}
