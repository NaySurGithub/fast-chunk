import com.google.gson.JsonParser;
import com.hivemc.chunker.conversion.WorldConverter;
import com.hivemc.chunker.conversion.encoding.bedrock.base.writer.BedrockLevelWriter;
import com.hivemc.chunker.conversion.encoding.bedrock.BedrockDataVersion;
import com.hivemc.chunker.conversion.encoding.bedrock.BedrockEncoders;
import com.hivemc.chunker.conversion.encoding.bedrock.util.BedrockChunkMetaData;
import com.hivemc.chunker.conversion.intermediate.column.biome.ChunkerBiome;
import com.hivemc.chunker.conversion.intermediate.world.Dimension;
import com.hivemc.chunker.conversion.intermediate.column.entity.type.ChunkerVanillaEntityType;
import com.hivemc.chunker.conversion.encoding.bedrock.v1_18_30.writer.ColumnWriter;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.ChunkerBlockIdentifier;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.BedrockResolvers;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.identifier.legacy.JavaLegacyBlockIDResolver;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.item.ChunkerVanillaItemType;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.identifier.legacy.JavaLegacyItemIDResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.JavaResolvers;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.banner.ChunkerBannerPattern;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.enchantment.ChunkerEnchantmentType;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.potion.ChunkerPotionType;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.potion.ChunkerEffectType;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.itemstack.JavaEffectResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.itemstack.JavaEffectIDResolver;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.itemstack.BedrockEffectIDResolver;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.trim.ChunkerTrimMaterial;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.trim.ChunkerTrimPattern;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.itemstack.JavaPotionTypeResolver;
import com.hivemc.chunker.resolver.Resolver;
import com.hivemc.chunker.resolver.hierarchy.KeyedHierarchyBasedResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.blockentity.legacy.JavaLegacyBlockEntityResolver;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.ChunkerItemStack;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.ChunkerItemProperty;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.horn.ChunkerHornInstrument;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.firework.ChunkerFireworkShape;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.map.ChunkerExplorerMap;
import com.hivemc.chunker.conversion.intermediate.column.chunk.itemstack.ChunkerDyeColor;
import com.hivemc.chunker.nbt.tags.array.IntArrayTag;
import com.hivemc.chunker.conversion.encoding.base.resolver.identifier.ChunkerBlockIdentifierResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.identifier.JavaBlockIdentifierResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.identifier.legacy.JavaLegacyBlockIdentifierResolver;
import com.hivemc.chunker.conversion.intermediate.column.chunk.identifier.type.block.states.vanilla.VanillaBlockStates;
import com.hivemc.chunker.conversion.encoding.base.resolver.identifier.ChunkerItemIdentifierResolver;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.identifier.BedrockItemIdentifierResolver;
import com.hivemc.chunker.conversion.encoding.bedrock.base.resolver.itemstack.BedrockItemStackResolver;
import com.hivemc.chunker.mapping.identifier.Identifier;
import com.hivemc.chunker.conversion.encoding.base.Converter;
import com.hivemc.chunker.conversion.encoding.java.JavaDataVersion;
import com.hivemc.chunker.conversion.encoding.java.JavaEncoders;
import com.hivemc.chunker.conversion.encoding.java.base.reader.JavaLevelReader;
import com.hivemc.chunker.conversion.intermediate.level.ChunkerLevel;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.entity.JavaPaintingMotiveResolver;
import com.hivemc.chunker.conversion.encoding.java.base.resolver.entity.legacy.JavaLegacyPaintingMotiveResolver;
import com.hivemc.chunker.conversion.intermediate.column.entity.PaintingEntity;
import com.hivemc.chunker.conversion.intermediate.level.ChunkerLevelSettings;
import com.hivemc.chunker.conversion.intermediate.level.annotations.Bedrock;
import com.hivemc.chunker.conversion.intermediate.level.annotations.CustomType;
import com.hivemc.chunker.conversion.intermediate.level.annotations.Java;
import com.hivemc.chunker.nbt.TagType;
import com.hivemc.chunker.nbt.io.Reader;
import com.hivemc.chunker.nbt.tags.Tag;
import com.hivemc.chunker.nbt.tags.collection.CompoundTag;
import com.hivemc.chunker.nbt.tags.collection.ListTag;
import com.hivemc.chunker.nbt.tags.primitive.StringTag;
import org.iq80.leveldb.Options;
import org.iq80.leveldb.ReadOptions;
import org.iq80.leveldb.impl.Iq80DBFactory;

import java.io.BufferedOutputStream;
import java.io.DataOutputStream;
import java.io.ByteArrayInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.lang.reflect.Field;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.OptionalInt;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.TreeMap;
import java.util.UUID;
import java.util.zip.DeflaterOutputStream;

/** Build-time world data and tests against the Java reference. */
public class WorldReference {
    private static String missingItem;
    private static String missingItemEntity;
    private static final Converter CONVERTER = new WorldConverter(UUID.randomUUID()) {
        @Override
        public void logMissingMapping(MissingMappingType type, String identifier) {
            if (type == MissingMappingType.ITEM) missingItem = identifier;
            if (type == MissingMappingType.ENTITY_TYPE) missingItemEntity = identifier;
        }
    };

    public static void main(String[] args) throws Exception {
        switch (args[0]) {
            case "rules" -> writeRules(Path.of(args[1]), args.length > 2 ? Path.of(args[2]) : null,
                    args.length > 3 ? Integer.parseInt(args[3]) : 3337,
                    args.length > 4 ? Integer.parseInt(args[4]) : 671);
            case "profiles" -> writeProfiles(Path.of(args[1]), Path.of(args[2]), Path.of(args[3]),
                    Integer.parseInt(args[4]));
            case "level" -> writeLevel(Path.of(args[1]), Path.of(args[2]));
            case "dump" -> dumpDatabase(Path.of(args[1]), Path.of(args[2]));
            case "compare-level" -> compareLevels(Path.of(args[1]), Path.of(args[2]));
            case "world-records" -> writeComparedWorldRecords(Path.of(args[1]), Path.of(args[2]));
            case "compare-tiles" -> compareTiles(Path.of(args[1]), Path.of(args[2]));
            case "compare-portals" -> comparePortals(Path.of(args[1]), Path.of(args[2]));
            case "compare-actors" -> compareActors(Path.of(args[1]), Path.of(args[2]));
            default -> throw new IllegalArgumentException("Unknown reference command");
        }
    }

    private static void writeComparedWorldRecords(Path expected, Path actual) throws Exception {
        compareLevels(expected.resolve("level.dat"), actual.resolve("level.dat"));
        for (var world : List.of(expected, actual)) {
            dumpDatabase(world.resolve("db"), world.resolve("records.bin"));
        }
    }

    private static void writeProfiles(Path plan, Path blocks, Path items, int javaVersion) throws Exception {
        try (var reader = Files.newBufferedReader(plan)) {
            for (var entry : JsonParser.parseReader(reader).getAsJsonArray()) {
                var profile = entry.getAsJsonObject();
                var directory = Path.of(profile.get("directory").getAsString());
                int protocol = profile.get("protocol").getAsInt();
                Files.createDirectories(directory);
                var terrain = directory.resolve("terrain.fcb");
                var rules = directory.resolve("level.nbt");
                var states = directory.resolve("block-states.nbt.zlib");
                TerrainReference.main(new String[]{"mappings", blocks.toString(), terrain.toString(),
                        Integer.toString(javaVersion), Integer.toString(protocol), states.toString()});
                writeRules(rules, items, javaVersion, protocol);
                packProfileFile(terrain, "FCBZ");
                packProfileFile(rules, "FCNZ");
            }
        }
    }

    private static void packProfileFile(Path path, String magic) throws IOException {
        int size = Math.toIntExact(Files.size(path));
        var temporary = Files.createTempFile(path.getParent(), path.getFileName().toString(), ".tmp");
        try {
            try (var output = new DataOutputStream(Files.newOutputStream(temporary))) {
                output.writeBytes(magic);
                output.writeInt(size);
                try (var compressed = new DeflaterOutputStream(output)) {
                    Files.copy(path, compressed);
                }
            }
            if (Files.size(temporary) < size) {
                Files.move(temporary, path, StandardCopyOption.REPLACE_EXISTING);
            }
        } finally {
            Files.deleteIfExists(temporary);
        }
    }

    private static void comparePortals(Path expected, Path actual) throws Exception {
        var a = portalRecords(expected);
        var b = portalRecords(actual);
        if (!a.equals(b)) throw new AssertionError("Portal records differ: " + a + " != " + b);
    }

    private static List<String> portalRecords(Path document) throws Exception {
        var entry = Tag.readBedrockNBT(Files.readAllBytes(document)).getCompound("data");
        var records = entry.getList("PortalRecords", CompoundTag.class, null);
        var serialized = new ArrayList<String>(records.size());
        for (var record : records) serialized.add(HexFormat.of().formatHex(Tag.writeBedrockNBT(record)));
        serialized.sort(String::compareTo);
        return serialized;
    }

    private static void writeRules(Path output, Path itemsReport, int javaVersion, int bedrockVersion) throws Exception {
        var reader = javaReader(javaVersion);
        var temp = Files.createTempDirectory("fast-chunk-level-rules");
        try {
            var template = new ChunkerLevel();
            var writer = bedrockWriter(temp, bedrockVersion);
            var bedrock = writer.buildResolvers(CONVERTER).build();
            int protocol = bedrock.dataVersion().getProtocolVersion();
            template.setSettings(ChunkerLevelSettings.fromNBT(new CompoundTag(0), reader, CONVERTER));
            var experiments = new ArrayList<Field>();
            for (var field : ChunkerLevelSettings.class.getDeclaredFields()) {
                if (field.getType() == boolean.class && field.isAnnotationPresent(Bedrock.class) &&
                        field.isAnnotationPresent(CustomType.class)) {
                    experiments.add(field);
                }
            }
            var sourceSettings = template.getSettings();
            template.setSettings(ChunkerLevelSettings.fromNBT(new CompoundTag(0), reader, CONVERTER));
            for (var experiment : experiments) experiment.setBoolean(template.getSettings(), false);
            writeSettings(writer, template);

            var rules = new ListTag<CompoundTag, Map<String, Tag<?>>>(TagType.COMPOUND, 32);
            for (var field : ChunkerLevelSettings.class.getDeclaredFields()) {
                var java = field.getAnnotation(Java.class);
                var bedrockRule = field.getAnnotation(Bedrock.class);
                if (java == null || bedrockRule == null || field.isAnnotationPresent(CustomType.class)) continue;
                var type = field.getType();
                byte mode;
                if (type == boolean.class) mode = 1;
                else if (type == int.class || type == long.class || type == byte.class) mode = 2;
                else if (type == String.class) mode = 3;
                else throw new IllegalArgumentException("Unsupported level rule type " + type);
                var rule = new CompoundTag(3);
                rule.put("source", java.value().isEmpty() ? field.getName() : java.value());
                rule.put("target", bedrockRule.value().isEmpty() ? field.getName() : bedrockRule.value());
                rule.put("mode", mode);
                rules.add(rule);
            }

            var manifest = new CompoundTag(4);
            manifest.put("javaVersion", javaVersion);
            manifest.put("bedrockVersion", bedrockVersion);
            if (protocol >= 503) {
                var column = writer.createWorldWriter().createColumnWriter(Dimension.OVERWORLD);
                var chunkVersion = ColumnWriter.class.getDeclaredMethod("getChunkVersion");
                var blendingVersion = ColumnWriter.class.getDeclaredMethod("getBlendingVersion");
                chunkVersion.setAccessible(true);
                blendingVersion.setAccessible(true);
                manifest.put("chunkVersion", (byte) chunkVersion.invoke(column));
                manifest.put("blendingVersion", (byte) blendingVersion.invoke(column));
            }
            manifest.put("defaults", Tag.readBedrockNBT(temp.resolve("level.dat").toFile()));
            manifest.put("rules", rules);
            var worldSettings = new CompoundTag(128);
            for (var field : ChunkerLevelSettings.class.getDeclaredFields()) {
                var bedrockRule = field.getAnnotation(Bedrock.class);
                if (bedrockRule == null || field.isAnnotationPresent(CustomType.class) ||
                        field.getName().equals("worldStartCount")) continue;
                var entry = new CompoundTag(2);
                entry.put("target", bedrockRule.value().isEmpty() ? field.getName() : bedrockRule.value());
                entry.put("boolean", (byte) (field.getType() == boolean.class ? 1 : 0));
                worldSettings.put(field.getName(), entry);
            }
            manifest.put("worldSettings", worldSettings);
            manifest.put("voidLayers", BedrockLevelWriter.VOID_WORD_STRING);
            var chunkMetadata = BedrockChunkMetaData.getMetaForVersion(writer.getVersion());
            if (chunkMetadata != null) {
                manifest.put("chunkMetadataHash", chunkMetadata.getHashBytes());
                manifest.put("chunkMetadataDictionary", chunkMetadata.encodeDictionary());
            }
            manifest.put("experiments", writeExperimentRules(writer, reader, template, sourceSettings,
                    experiments, temp.resolve("level.dat")));
            var paintings = new CompoundTag(32);
            var javaMotives = new JavaPaintingMotiveResolver(reader.getVersion());
            var legacyMotives = new JavaLegacyPaintingMotiveResolver(reader.getVersion());
            for (var motive : PaintingEntity.Motive.values()) {
                javaMotives.from(motive).ifPresent(name -> {
                    var item = new CompoundTag(3);
                    item.put("width", motive.getWidth());
                    item.put("height", motive.getHeight());
                    item.put("name", bedrock.writePaintingMotive(motive));
                    paintings.put(name, item);
                    if (javaVersion < 1519) legacyMotives.from(motive).ifPresent(oldName -> paintings.put(oldName, item));
                });
            }
            manifest.put("paintings", paintings);
            var shades = new byte[256];
            for (int i = 0; i < shades.length; i++) shades[i] = (byte) i;
            var java = reader.buildResolvers(CONVERTER).build();
            manifest.put("mapColors", java.readMapColors(shades));
            writeEffectMappings(manifest, java, bedrock);
            manifest.put("entityNames", writeIdentifiers(ChunkerVanillaEntityType.values(),
                    java.entityTypeResolver(), bedrock.entityTypeResolver()));
            var entityDiagnosticNames = new CompoundTag(128);
            for (var type : ChunkerVanillaEntityType.values()) {
                java.entityTypeResolver().from(type).ifPresent(name -> entityDiagnosticNames.put(name, type.name()));
            }
            manifest.put("entityDiagnosticNames", entityDiagnosticNames);
            writeBlockEntityRegistry(manifest, java);
            var biomeDiagnosticNames = new CompoundTag(128);
            for (var biome : ChunkerBiome.ChunkerVanillaBiome.values()) {
                for (var identifier : List.of(biome.getJavaIdentifier(), biome.getBedrockIdentifier())) {
                    identifier.ifPresent(name -> biomeDiagnosticNames.put(name,
                            ChunkerBiome.ChunkerVanillaBiome.find(name).orElseThrow().name()));
                }
            }
            manifest.put("biomeDiagnosticNames", biomeDiagnosticNames);
            manifest.put("customEntityNames", (byte) (java.entityTypeResolver().to("fast_chunk:entity")
                    .flatMap(bedrock.entityTypeResolver()::from).isPresent() ? 1 : 0));
            manifest.put("structurePlayerId", (byte) (bedrock.dataVersion().getVersion()
                    .isGreaterThanOrEqual(1, 21, 20) ? 1 : 0));
            writeEnchantments(manifest, java, bedrock);
            if (javaVersion < 1519) manifest.put("legacyItemIds", writeLegacyItemIds(java));
            writeTrimMappings(manifest, "trimPatterns", "sourceTrimPatterns", ChunkerTrimPattern.values(),
                    java.trimPatternResolver(), bedrock.trimPatternResolver());
            writeTrimMappings(manifest, "trimMaterials", "sourceTrimMaterials", ChunkerTrimMaterial.values(),
                    java.trimMaterialResolver(), bedrock.trimMaterialResolver());
            manifest.put("bannerPatterns", writeBannerPatterns(
                    java.bannerPatternResolver(), bedrock.bannerPatternResolver()));
            manifest.put("bannerShortNames", writeBannerPatterns(
                    java.bannerPatternShortNameResolver(), bedrock.bannerPatternResolver()));
            manifest.put("bannerItemPatterns", (byte) 1);
            if (itemsReport != null) {
                var simpleItems = new CompoundTag(128);
                var simpleTargets = new CompoundTag(128);
                var itemBlocks = new CompoundTag(128);
                var itemDiagnostics = new CompoundTag(128);
                var items = writeItemMappings(itemsReport, java, bedrock, simpleItems, simpleTargets, itemBlocks, itemDiagnostics);
                manifest.put("items", items);
                manifest.put("sherdWarnings", writeSherdWarnings(items, java, bedrock));
                manifest.put("itemDiagnostics", itemDiagnostics);
                if (javaVersion >= 169) {
                    manifest.put("spawnEggs", writeSpawnEggOverrides(java, bedrock, itemDiagnostics));
                }
                if (javaVersion < 3837) {
                    for (String name : List.of("minecraft:decorated_pot", "minecraft:chiseled_bookshelf",
                            "minecraft:campfire", "minecraft:soul_campfire")) {
                        if (!itemDiagnostics.contains(name)) continue;
                        var probe = new CompoundTag(3);
                        probe.put("id", name);
                        probe.put("Count", (byte) 1);
                        probe.getOrCreateCompound("tag").getOrCreateCompound("BlockEntityTag").put("id", name);
                        writeMissingItemTemplates(itemDiagnostics, name + "/block_entity", probe, java, bedrock);
                    }
                }
                manifest.put("itemBlockSources", itemBlocks);
                manifest.put("adventureBlocks", writeAdventureBlocks(java, bedrock));
                var lodestone = bedrock.writeItem(new ChunkerItemStack(ChunkerVanillaItemType.LODESTONE_COMPASS));
                manifest.put("lodestoneCompass", lodestone.orElseGet(() -> new CompoundTag(0)));
                if (lodestone.isEmpty() && javaVersion >= 1519) {
                    writeMissingLodestoneTemplate(java, bedrock, itemDiagnostics);
                }
                manifest.put("lodestoneTracking", (byte) (bedrock.dataVersion().getVersion().isGreaterThanOrEqual(1, 16, 0) ? 1 : 0));
                var aliases = new CompoundTag(8);
                BedrockItemStackResolver.FIXED_LEGACY_NAMES.forEach(aliases::put);
                manifest.put("itemBlockNames", aliases);
                manifest.put("simpleItems", simpleItems);
                manifest.put("simpleItemTargets", simpleTargets);
                manifest.put("itemSources", writeItemSources(java));
                if (javaVersion < 1519) {
                    manifest.put("legacyItemSources", writeLegacyItemSources(java));
                }
                manifest.put("itemBlockTargets", new ItemTargets(bedrock).defaults());
                if (java.dataVersion().getVersion().isLessThan(1, 9, 0)) {
                    manifest.put("numericPotions", writeNumericPotions(java, bedrock));
                } else {
                    manifest.put("potions", writePotions(java, bedrock));
                    var potionNames = new CompoundTag(48);
                    var potionResolver = new JavaPotionTypeResolver(java.dataVersion().getVersion());
                    for (var potion : ChunkerPotionType.values()) {
                        potionResolver.from(potion).ifPresent(name -> potionNames.put(name, (byte) 1));
                    }
                    manifest.put("sourcePotions", potionNames);
                }
                manifest.put("explorerMaps", writeExplorerMaps(java, bedrock));
                if (javaVersion >= 1519) {
                    var hornNames = new CompoundTag(8);
                    for (var instrument : ChunkerHornInstrument.values()) {
                        hornNames.put(java.writeHornInstrument(instrument), (byte) 1);
                    }
                    manifest.put("sourceHorns", hornNames);
                    manifest.put("horns", writeHorns(java, bedrock, itemDiagnostics));
                }
                manifest.put("stews", writeStews(java, bedrock));
                writeMissingStewTemplate(java, bedrock, itemDiagnostics);
                writeFireworkMappings(manifest);
            }
            Files.write(output, Tag.writeBedrockNBT(manifest));
        } finally {
            Files.deleteIfExists(temp.resolve("level.dat"));
            Files.delete(temp);
        }
    }

    private static CompoundTag writeHorns(JavaResolvers java, BedrockResolvers bedrock, CompoundTag diagnostics) {
        var result = new CompoundTag(8);
        boolean components = java.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5);
        for (var instrument : ChunkerHornInstrument.values()) {
            var name = java.writeHornInstrument(instrument);
            var input = new CompoundTag(3);
            input.put("id", "minecraft:goat_horn");
            if (components) {
                input.put("count", 1);
                input.getOrCreateCompound("components").put("minecraft:instrument", name);
            } else {
                input.put("Count", (byte) 1);
                input.getOrCreateCompound("tag").put("instrument", name);
            }
            var converted = java.readItem(input);
            if (!converted.getIdentifier().isAir()) {
                bedrock.writeItem(converted).ifPresentOrElse(tag -> result.put(name, tag), () ->
                        writeMissingItemTemplates(diagnostics, "minecraft:goat_horn/" + name, input, java, bedrock));
            }
        }
        return result;
    }

    private static CompoundTag writeSherdWarnings(CompoundTag items, JavaResolvers java, BedrockResolvers bedrock) {
        var warnings = new CompoundTag(16);
        for (String name : items.getValue().keySet()) {
            if (!name.endsWith("_pottery_sherd") || items.getCompound(name).contains("Name")) continue;
            var sherd = java.readItemIdentifier(new Identifier(name));
            missingItem = null;
            bedrock.writeItemIdentifier(sherd);
            if (missingItem != null) warnings.put(name, missingItem);
        }
        return warnings;
    }

    private static CompoundTag writeSpawnEggOverrides(JavaResolvers java, BedrockResolvers bedrock, CompoundTag diagnostics) {
        var result = new CompoundTag(128);
        boolean components = java.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5);
        var input = new CompoundTag(3);
        input.put("id", java.dataVersion().getDataVersion() < 1519 ? "minecraft:spawn_egg" : "minecraft:cow_spawn_egg");
        if (components) input.put("count", 1);
        else input.put("Count", (byte) 1);
        var entity = input.getOrCreateCompound(components ? "components" : "tag")
                .getOrCreateCompound(components ? "minecraft:entity_data" : "EntityTag");
        for (var type : ChunkerVanillaEntityType.values()) {
            java.entityTypeResolver().from(type).ifPresent(name -> {
                entity.put("id", name);
                var output = bedrock.writeItem(java.readItem(input));
                result.put(name, output.orElseGet(() -> new CompoundTag(0)));
                if (output.isEmpty()) writeMissingItemTemplates(diagnostics, "#spawnEgg/" + name, input, java, bedrock);
            });
        }
        entity.put("id", "fast_chunk:entity");
        if (java.entityTypeResolver().to("fast_chunk:entity").isPresent()) {
            bedrock.writeItem(java.readItem(input)).ifPresent(value -> result.put("#custom", value));
        }
        return result;
    }

    private static void writeMissingLodestoneTemplate(JavaResolvers java, BedrockResolvers bedrock, CompoundTag diagnostics) {
        var input = new CompoundTag(3);
        input.put("id", "minecraft:compass");
        if (java.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5)) {
            input.put("count", 1);
            var target = input.getOrCreateCompound("components").getOrCreateCompound("minecraft:lodestone_tracker")
                    .getOrCreateCompound("target");
            target.put("dimension", "minecraft:overworld");
            target.put("pos", new int[]{0, 0, 0});
        } else {
            input.put("Count", (byte) 1);
            input.getOrCreateCompound("tag").getOrCreateCompound("LodestonePos");
        }
        writeMissingItemTemplates(diagnostics, "minecraft:compass/lodestone", input, java, bedrock);
    }

    private static void writeMissingStewTemplate(JavaResolvers java, BedrockResolvers bedrock, CompoundTag diagnostics) {
        if (!diagnostics.contains("minecraft:suspicious_stew")) return;
        var input = new CompoundTag(3);
        input.put("id", "minecraft:suspicious_stew");
        var effects = new ListTag<CompoundTag, Map<String, Tag<?>>>(TagType.COMPOUND, 1);
        var effect = new CompoundTag(2);
        effect.put("id", "minecraft:poison");
        effect.put("duration", 42);
        effects.add(effect);
        if (java.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5)) {
            input.put("count", 1);
            input.getOrCreateCompound("components").put("minecraft:suspicious_stew_effects", effects);
        } else {
            input.put("Count", (byte) 1);
            input.getOrCreateCompound("tag").put("effects", effects);
        }
        writeMissingItemTemplates(diagnostics, "minecraft:suspicious_stew/effects", input, java, bedrock);
    }

    private static CompoundTag writeStews(JavaResolvers java, BedrockResolvers bedrock) {
        var result = new CompoundTag(11);
        for (short aux = 0; aux <= 10; aux++) {
            var source = new CompoundTag(3);
            source.put("Name", "minecraft:suspicious_stew");
            source.put("Count", (byte) 1);
            source.put("Damage", aux);
            var item = bedrock.readItem(source);
            var stew = item.get(ChunkerItemProperty.STEW_EFFECT);
            if (stew == null || stew.getEffects().size() != 1) continue;
            var effect = stew.getEffects().entrySet().iterator().next();
            var key = java.writeEffect(effect.getKey()) + "/" + effect.getValue();
            bedrock.writeItem(item).ifPresent(tag -> result.put(key, tag));
        }
        return result;
    }

    private static void writeFireworkMappings(CompoundTag manifest) {
        var palette = new int[ChunkerDyeColor.values().length * 2];
        for (var color : ChunkerDyeColor.values()) {
            palette[color.getID() * 2] = color.getJavaRGB();
            palette[color.getID() * 2 + 1] = color.getBedrockRGB();
        }
        manifest.put("fireworkColors", new IntArrayTag(palette));
        var shapes = new CompoundTag(5);
        for (var shape : ChunkerFireworkShape.values()) shapes.put(shape.getName(), (byte) shape.getID());
        manifest.put("fireworkShapes", shapes);
    }

    private static void writeEffectMappings(CompoundTag manifest, JavaResolvers java, BedrockResolvers bedrock) {
        var sourceNames = new JavaEffectResolver(java.dataVersion().getVersion());
        var sourceIds = new JavaEffectIDResolver(java.dataVersion().getVersion());
        var target = new BedrockEffectIDResolver(bedrock.dataVersion().getVersion());
        var names = new CompoundTag(48);
        var ids = new CompoundTag(48);
        var diagnostics = new CompoundTag(48);
        for (var effect : ChunkerEffectType.values()) {
            int mapped = target.from(effect).orElse(0);
            sourceNames.from(effect).ifPresent(name -> {
                names.put(name, mapped);
                var diagnostic = new CompoundTag(2);
                diagnostic.put("order", effect.ordinal());
                diagnostic.put("name", effect.name());
                diagnostics.put(name, diagnostic);
            });
            sourceIds.from(effect).ifPresent(id -> ids.put(id.toString(), mapped));
        }
        manifest.put("effectNames", names);
        manifest.put("effectIds", ids);
        manifest.put("effectDiagnosticNames", diagnostics);
    }

    private static ListTag<CompoundTag, Map<String, Tag<?>>> writeExperimentRules(BedrockLevelWriter writer,
            JavaLevelReader reader, ChunkerLevel template, ChunkerLevelSettings sourceSettings,
            List<Field> experiments, Path level) throws Exception {
        var result = new ListTag<CompoundTag, Map<String, Tag<?>>>(TagType.COMPOUND, experiments.size());
        var packSettings = new TreeMap<String, ChunkerLevelSettings>();
        for (String pack : List.of("update_1_20", "update_1_21", "winter_drop")) {
            var packs = new CompoundTag(1);
            var enabled = new ListTag<StringTag, String>(TagType.STRING, 1);
            enabled.add(new StringTag(pack));
            packs.put("Enabled", enabled);
            var withPack = new CompoundTag(1);
            withPack.put("DataPacks", packs);
            packSettings.put(pack, ChunkerLevelSettings.fromNBT(withPack, reader, CONVERTER));
        }

        for (var experiment : experiments) {
            experiment.setBoolean(template.getSettings(), true);
            writeSettings(writer, template);
            experiment.setBoolean(template.getSettings(), false);
            var written = Tag.readBedrockNBT(level.toFile());
            var values = written.getCompound("experiments");
            if (values == null) continue;
            var rule = new CompoundTag(5);
            rule.put("name", experiment.getName());
            boolean defaultValue = experiment.getBoolean(sourceSettings);
            rule.put("default", (byte) (defaultValue ? 1 : 0));
            if (!defaultValue) {
                for (var entry : packSettings.entrySet()) {
                    if (experiment.getBoolean(entry.getValue())) rule.put("dataPack", entry.getKey());
                }
            }
            var keys = new ArrayList<>(written.getValue().keySet());
            rule.put("before", keys.get(keys.indexOf("experiments") + 1));
            rule.put("values", values);
            result.add(rule);
        }
        return result;
    }

    private static void writeEnchantments(CompoundTag manifest, JavaResolvers java, BedrockResolvers bedrock) {
        var mappings = new CompoundTag(42);
        var names = new CompoundTag(42);
        boolean numeric = !java.dataVersion().getVersion().isGreaterThanOrEqual(1, 13, 0);
        for (var type : ChunkerEnchantmentType.values()) {
            var name = java.enchantmentResolver().from(type);
            var id = bedrock.enchantmentIDResolver().from(type);
            var legacy = numeric ? java.enchantmentIDResolver().from(type).map(value -> "#" + value)
                    : Optional.<String>empty();
            if (id.isEmpty()) {
                name.ifPresent(value -> names.put(value, type.name()));
                legacy.ifPresent(value -> names.put(value, type.name()));
                continue;
            }
            var entry = new CompoundTag(2);
            entry.put("order", type.ordinal());
            entry.put("id", id.get().intValue());
            name.ifPresent(value -> mappings.put(value, entry));
            legacy.ifPresent(value -> mappings.put(value, entry));
        }
        manifest.put("enchantments", mappings);
        manifest.put("enchantmentDiagnosticNames", names);
    }

    private static <T> CompoundTag writeIdentifiers(T[] types, Resolver<String, T> source, Resolver<String, T> target) {
        var mappings = new CompoundTag(types.length);
        for (var type : types) {
            source.from(type).ifPresent(name -> target.from(type).ifPresent(mapped -> mappings.put(name, mapped)));
        }
        return mappings;
    }

    private static <T extends Enum<T>> void writeTrimMappings(CompoundTag manifest, String targetKey, String sourceKey,
            T[] types, Resolver<String, T> source, Resolver<String, T> target) {
        var names = new CompoundTag(types.length);
        for (var type : types) {
            source.from(type).ifPresent(name -> names.put(name, type.name()));
        }
        manifest.put(sourceKey, names);
        manifest.put(targetKey, writeIdentifiers(types, source, target));
    }

    private static CompoundTag writeBannerPatterns(Resolver<String, ChunkerBannerPattern> source,
                                                   Resolver<String, ChunkerBannerPattern> target) {
        var mappings = new CompoundTag(48);
        for (var pattern : ChunkerBannerPattern.values()) {
            // A known Java pattern can create item NBT even if Bedrock has no corresponding pattern.
            source.from(pattern).ifPresent(name -> mappings.put(name, target.from(pattern).orElse("")));
        }
        return mappings;
    }

    private static ListTag<CompoundTag, Map<String, Tag<?>>> writeNumericPotions(JavaResolvers reader,
                                                                                 BedrockResolvers writer) {
        var variants = new ListTag<CompoundTag, Map<String, Tag<?>>>(TagType.COMPOUND, 256);
        var input = new CompoundTag(3);
        input.put("id", "minecraft:potion");
        input.put("Count", (byte) 1);
        // Keep the low seven potion bits, then the splash flag, in the same order as the native table.
        for (int splash : new int[]{0, 0x4000}) {
            for (int effect = 0; effect < 128; effect++) {
                input.put("Damage", (short) (splash | effect));
                variants.add(writer.writeItem(reader.readItem(input)).orElseThrow());
            }
        }
        return variants;
    }

    private static CompoundTag writePotions(JavaResolvers reader, BedrockResolvers writer) {
        var result = new CompoundTag(4);
        var ids = new JavaPotionTypeResolver(reader.dataVersion().getVersion());
        boolean components = reader.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5);
        for (String item : java.util.List.of("minecraft:potion", "minecraft:splash_potion",
                "minecraft:lingering_potion", "minecraft:tipped_arrow")) {
            var variants = new CompoundTag(48);
            for (var potion : ChunkerPotionType.values()) {
                ids.from(potion).ifPresent(name -> {
                    var input = new CompoundTag(3);
                    input.put("id", item);
                    if (components) {
                        input.put("count", 1);
                        input.getOrCreateCompound("components").getOrCreateCompound("minecraft:potion_contents").put("potion", name);
                    } else {
                        input.put("Count", (byte) 1);
                        input.getOrCreateCompound("tag").put("Potion", name);
                    }
                    var converted = reader.readItem(input);
                    if (!converted.getIdentifier().isAir()) {
                        writer.writeItem(converted).ifPresent(tag -> variants.put(name, tag));
                    }
                });
            }
            result.put(item, variants);
        }
        return result;
    }

    private static CompoundTag writeExplorerMaps(JavaResolvers reader, BedrockResolvers writer) {
        var result = new CompoundTag(16);
        var version = reader.dataVersion().getVersion();
        if (version.isGreaterThanOrEqual(26, 3, 0)) return result;

        boolean components = version.isGreaterThanOrEqual(1, 20, 5);
        for (var structure : ChunkerExplorerMap.values()) {
            var key = components ? reader.mapDecorationResolver().from(structure)
                    : reader.mapDecorationIDResolver().from(structure).map(Object::toString);
            if (key.isEmpty()) continue;
            var map = new ChunkerItemStack(ChunkerVanillaItemType.FILLED_MAP);
            map.put(ChunkerItemProperty.EXPLORER_MAP, structure);
            writer.writeItem(map).ifPresent(tag -> result.put(key.get(), tag));
        }
        return result;
    }

    private static void writeBlockEntityRegistry(CompoundTag manifest, JavaResolvers reader)
            throws ReflectiveOperationException {
        var field = KeyedHierarchyBasedResolver.class.getDeclaredField("keyLookup");
        field.setAccessible(true);
        var registry = (Map<?, ?>) field.get(reader.blockEntityResolver());
        var ids = new CompoundTag(registry.size());
        for (String id : registry.keySet().stream().map(String.class::cast).sorted().toList()) {
            ids.put(id, (byte) 1);
        }
        manifest.put("javaBlockEntityKeys", ids);
        if (reader.blockEntityResolver() instanceof JavaLegacyBlockEntityResolver) {
            var aliases = new CompoundTag(32);
            new TreeMap<>(JavaLegacyBlockEntityResolver.OLD_TO_NEW_ID.inverse()).forEach(aliases::put);
            manifest.put("javaLegacyBlockEntityNames", aliases);
        }
    }

    private static CompoundTag writeLegacyItemIds(JavaResolvers reader) {
        var ids = new JavaLegacyItemIDResolver(reader.dataVersion().getVersion());
        var result = new CompoundTag(512);
        ids.getMapping().inverse().forEach((id, name) -> result.put(id.toString(), name));
        return result;
    }

    private static void writeLegacyItemMappings(CompoundTag result, CompoundTag itemBlocks, CompoundTag diagnostics,
                                                JavaResolvers reader, BedrockResolvers writer) {
        var ids = new JavaLegacyItemIDResolver(reader.dataVersion().getVersion());
        var blockIds = new JavaLegacyBlockIDResolver(reader.dataVersion().getVersion());
        var names = new java.util.TreeSet<>(ids.getMapping().forward().keySet());
        names.addAll(blockIds.getMapping().forward().keySet());
        for (var item : ChunkerVanillaItemType.values()) {
            reader.chunkerItemIdentifierResolver().from(new ChunkerItemStack(item))
                    .ifPresent(identifier -> names.add(identifier.getIdentifier()));
        }
        for (String name : names) {
            var input = new CompoundTag(3);
            input.put("id", name);
            input.put("Count", (byte) 1);
            int variants = name.equals("minecraft:spawn_egg") ? 256 : 16;
            for (int data = 0; data < variants; data++) {
                input.put("Damage", (short) data);
                var converted = reader.readItem(input);
                if (converted.getIdentifier().isAir()) continue;
                var key = data == 0 ? name : name + "#" + data;
                var item = writer.writeItem(converted);
                if (item.isPresent()) {
                    result.put(key, item.get());
                    if (item.get().contains("Block") && converted.getIdentifier() instanceof ChunkerBlockIdentifier block) {
                        itemBlocks.put(key, TerrainReference.itemBlockStates(block));
                    }
                } else {
                    result.put(key, new CompoundTag(0));
                    writeMissingItemTemplates(diagnostics, key, input, reader, writer);
                }
            }
        }
        for (var type : ChunkerVanillaEntityType.values()) {
            reader.entityTypeResolver().from(type).ifPresent(name -> {
                var input = new CompoundTag(3);
                input.put("id", "minecraft:spawn_egg");
                input.put("Count", (byte) 1);
                input.getOrCreateCompound("tag").getOrCreateCompound("EntityTag").put("id", name);
                var converted = reader.readItem(input);
                if (!converted.getIdentifier().isAir()) {
                    writer.writeItem(converted).ifPresent(value -> result.put("#egg/" + name, value));
                }
            });
        }

    }

    private static CompoundTag writeLegacyItemSources(JavaResolvers reader) throws ReflectiveOperationException {
        var sources = writeItemSources(reader);
        var variants = new CompoundTag(128);
        for (String name : sources.getValue().keySet()) {
            if (sources.getByte(name, (byte) 0) != 3) continue;
            var routes = new CompoundTag(16);
            var fallback = reader.chunkerItemIdentifierResolver().to(new Identifier(name));
            routes.put("default", (byte) (fallback.isEmpty() ? 0 :
                    (fallback.get().getIdentifier() instanceof ChunkerBlockIdentifier ? 2 : 1)));
            int limit = name.equals("minecraft:spawn_egg") ? 256 : 16;
            for (int data = 0; data < limit; data++) {
                var item = reader.chunkerItemIdentifierResolver().to(Identifier.fromData(name, OptionalInt.of(data)));
                byte route = (byte) (item.isEmpty() ? 0 :
                        (item.get().getIdentifier() instanceof ChunkerBlockIdentifier ? 2 : 1));
                routes.put(Integer.toString(data), route);
            }
            variants.put(name, routes);
        }
        return variants;
    }

    private static CompoundTag writeAdventureBlocks(JavaResolvers java, BedrockResolvers bedrock)
            throws ReflectiveOperationException {
        var version = java.dataVersion().getVersion();
        ChunkerBlockIdentifierResolver resolver = version.isGreaterThanOrEqual(1, 13, 0)
                ? new JavaBlockIdentifierResolver(CONVERTER, version, true, true)
                : new JavaLegacyBlockIdentifierResolver(CONVERTER, version, true, true);
        var field = ChunkerBlockIdentifierResolver.class.getDeclaredField("inputToChunker");
        field.setAccessible(true);
        var names = ((Map<?, ?>) field.get(resolver)).keySet();
        var result = new CompoundTag(names.size());
        for (Object name : names) {
            var block = resolver.to(new Identifier((String) name));
            if (block.isEmpty()) continue;
            var conversion = new CompoundTag(1);
            if (block.get().isAir()) {
                conversion.put("air", (byte) 1);
            } else {
                var state = block.get().copyWithout(VanillaBlockStates.WATERLOGGED);
                var target = bedrock.writeItemBlockIdentifier(state, false);
                if (target.isEmpty()) conversion.put("warning", state.toString());
                else if (!target.get().getIdentifier().equals("minecraft:air")) {
                    conversion.put("name", target.get().getIdentifier());
                }
            }
            result.put((String) name, conversion);
        }
        return result;
    }

    private static CompoundTag writeItemSources(JavaResolvers reader) throws ReflectiveOperationException {
        var field = ChunkerItemIdentifierResolver.class.getDeclaredField("inputToChunker");
        field.setAccessible(true);
        var resolver = reader.chunkerItemIdentifierResolver();
        var result = new CompoundTag(512);
        if (!(resolver instanceof ChunkerItemIdentifierResolver)) return result;
        var entries = (Map<?, ?>) field.get(resolver);
        for (var entry : entries.entrySet()) {
            String name = (String) entry.getKey();
            var states = (ChunkerItemIdentifierResolver.InputStateGrouping<?, ?, ?, ?, ?>) entry.getValue();
            if (states.getGroups().size() != 1 || !states.getGroups().firstKey().isEmpty()) {
                result.put(name, (byte) 3); // Source classification depends on the raw item states.
                continue;
            }
            var item = resolver.to(new Identifier(name)).orElseThrow();
            result.put(name, (byte) (item.getIdentifier() instanceof ChunkerBlockIdentifier ? 2 : 1));
        }
        return result;
    }

    private static final class ItemTargets extends BedrockItemIdentifierResolver {
        private ItemTargets(BedrockResolvers writer) {
            super(CONVERTER, writer.dataVersion().getVersion(), false);
        }

        private CompoundTag defaults() {
            var result = new CompoundTag(32);
            for (String name : inputToChunker.keySet()) {
                var decoded = to(new Identifier(name));
                if (decoded.isPresent() && decoded.get().getIdentifier() instanceof ChunkerBlockIdentifier block) {
                    var written = from(new ChunkerItemStack(block));
                    if (written.isPresent()) result.put(name, written.get().getDataValue().orElse(0));
                }
            }
            return result;
        }
    }

    private static void writeMissingItemTemplates(CompoundTag diagnostics, String key, CompoundTag input,
                                                  JavaResolvers reader, BedrockResolvers writer) {
        boolean components = reader.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5);
        boolean legacy = reader.dataVersion().getDataVersion() < 1519;
        var templates = new CompoundTag(5);
        for (String kind : List.of("absent", "empty", "damage", "repair", "damage_repair")) {
            var probe = input.clone();
            boolean damage = kind.contains("damage");
            boolean repair = kind.contains("repair");
            if (!kind.equals("absent")) {
                var properties = probe.getOrCreateCompound(components ? "components" : "tag");
                if (damage) {
                    if (legacy) properties.put("Damage", (short) 42);
                    else properties.put(components ? "minecraft:damage" : "Damage", 42);
                }
                if (repair) properties.put(components ? "minecraft:repair_cost" : "RepairCost", 42);
            }
            var stack = reader.readItem(probe);
            if (stack.getIdentifier().isAir()) continue;
            stack.put(ChunkerItemProperty.AMOUNT, 1429486117);
            if (damage) {
                if (stack.get(ChunkerItemProperty.DURABILITY) == null) continue;
                stack.put(ChunkerItemProperty.DURABILITY, 1429486118);
            }
            if (repair) {
                if (stack.get(ChunkerItemProperty.REPAIR_COST) == null) continue;
                stack.put(ChunkerItemProperty.REPAIR_COST, 1429486119);
            }
            missingItem = null;
            missingItemEntity = null;
            if (writer.writeItem(stack).isEmpty() && (missingItem != null || missingItemEntity != null)) {
                var warnings = new CompoundTag(2);
                if (missingItem != null) {
                    var warning = missingItem.replace("1429486117", "{amount}")
                            .replace("1429486118", "{damage}").replace("1429486119", "{repair}")
                            .replace("ChunkerStewEffect{effects={POISON=42}}", "{stew}");
                    if (key.equals("minecraft:compass/lodestone")) {
                        warning = warning.replaceFirst("ChunkerLodestoneData\\{[^}]*}", "{lodestone}");
                    }
                    if (key.equals("minecraft:decorated_pot") || key.equals("minecraft:decorated_pot/block_entity")) {
                        warning = warning.replaceFirst("(DecoratedPotBlockEntity@)[0-9a-f]+", "$1{sherds}");
                    }
                    if (key.endsWith("_shelf") || key.startsWith("minecraft:chiseled_bookshelf") || key.contains("campfire")) {
                        warning = warning.replaceFirst("((?:Shelf|ChiseledBookshelf|Campfire)BlockEntity@)[0-9a-f]+", "$1{slots}");
                    }
                    if (key.equals("minecraft:beehive/block_entity") || key.equals("minecraft:bee_nest/block_entity")) {
                        warning = warning.replaceFirst("(BeehiveBlockEntity@)[0-9a-f]+", "$1{hive}");
                    }
                    warnings.put("item", warning);
                }
                if (missingItemEntity != null) warnings.put("entityType", missingItemEntity);
                templates.put(kind, warnings);
            }
        }
        if (templates.size() > 0) diagnostics.put(key, templates);
    }

    private static CompoundTag writeItemMappings(Path report, JavaResolvers reader, BedrockResolvers writer,
                                                 CompoundTag simpleItems, CompoundTag simpleTargets, CompoundTag itemBlocks,
                                                 CompoundTag diagnostics) throws Exception {
        var result = new CompoundTag(128);
        result.put("minecraft:air", writer.writeItem(new ChunkerItemStack(ChunkerBlockIdentifier.AIR)).orElseThrow());
        if (!reader.dataVersion().getVersion().isGreaterThanOrEqual(1, 13, 0)) {
            writeLegacyItemMappings(result, itemBlocks, diagnostics, reader, writer);
            return result;
        }
        try (var source = Files.newBufferedReader(report)) {
            var items = JsonParser.parseReader(source).getAsJsonObject();
            for (String name : items.keySet()) {
                var javaItem = new CompoundTag(2);
                javaItem.put("id", name);
                if (reader.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5)) javaItem.put("count", 1);
                else javaItem.put("Count", (byte) 1);
                var converted = reader.readItem(javaItem);
                if (!converted.getIdentifier().isAir()) {
                    var output = writer.writeItem(converted);
                    var item = output.orElseGet(() -> new CompoundTag(0));
                    result.put(name, item);
                    if (output.isEmpty()) {
                        writeMissingItemTemplates(diagnostics, name, javaItem, reader, writer);
                        if (name.equals("minecraft:beehive") || name.equals("minecraft:bee_nest")) {
                            var attached = javaItem.clone();
                            boolean components = reader.dataVersion().getVersion().isGreaterThanOrEqual(1, 20, 5);
                            attached.getOrCreateCompound(components ? "components" : "tag")
                                    .getOrCreateCompound(components ? "minecraft:block_entity_data" : "BlockEntityTag")
                                    .put("id", "minecraft:beehive");
                            writeMissingItemTemplates(diagnostics, name + "/block_entity", attached, reader, writer);
                        }
                    }
                    if (converted.getIdentifier() instanceof ChunkerBlockIdentifier block) {
                        itemBlocks.put(name, TerrainReference.itemBlockStates(block));
                    } else if (item.contains("Name") && !item.contains("Block") && !item.contains("tag")) {
                        simpleItems.put(name, (byte) 1);
                        simpleTargets.put(item.getString("Name"), (byte) 1);
                    }
                }
            }
        }
        return result;
    }

    private static void writeLevel(Path input, Path outputDir) throws Exception {
        var world = new ChunkerLevel();
        world.setSettings(ChunkerLevelSettings.fromNBT(Tag.readGZipJavaNBT(input.toFile()), javaReader(3337), CONVERTER));
        writeSettings(bedrockWriter(outputDir, 671), world);
    }

    private static JavaLevelReader javaReader(int version) {
        var source = JavaDataVersion.getNearestVersion(version);
        if (source.getDataVersion() != version) throw new IllegalArgumentException("Expected an exact Java DataVersion");
        return JavaEncoders.getNearestEncoder(source).readerConstructor()
                .construct(Path.of(".").toFile(), source.getVersion(), CONVERTER);
    }

    private static void compareLevels(Path expected, Path actual) throws Exception {
        try (var a = new DataInputStream(Files.newInputStream(expected));
             var b = new DataInputStream(Files.newInputStream(actual))) {
            if (a.readInt() != b.readInt()) throw new AssertionError("Bedrock level.dat storage versions differ");
        }
        var reference = Tag.readBedrockNBT(expected.toFile());
        var nativeLevel = Tag.readBedrockNBT(actual.toFile());
        reference.remove("LastPlayed");
        nativeLevel.remove("LastPlayed");
        if (!reference.equals(nativeLevel)) {
            var names = new java.util.TreeSet<>(reference.getValue().keySet());
            names.addAll(nativeLevel.getValue().keySet());
            for (String name : names) {
                if (!java.util.Objects.equals(reference.get(name), nativeLevel.get(name))) {
                    System.err.println(name + ": Chunker " + reference.get(name) + ", native " + nativeLevel.get(name));
                }
            }
            throw new AssertionError("Native level.dat did not match reference settings");
        }
        if (!java.util.Arrays.equals(Tag.writeBedrockNBT(reference), Tag.writeBedrockNBT(nativeLevel))) {
            throw new AssertionError("The stable level.dat bytes differ");
        }
    }

    private static java.util.List<CompoundTag> readTiles(Path file) throws Exception {
        var data = new DataInputStream(new ByteArrayInputStream(Files.readAllBytes(file)));
        var reader = Reader.toBedrockReader(data);
        var values = new java.util.ArrayList<CompoundTag>();
        while (data.available() > 0) values.add(Tag.decodeNamed(reader, CompoundTag.class).tag());
        return values;
    }

    private static void compareTiles(Path expected, Path actual) throws Exception {
        var a = readTiles(expected);
        var b = readTiles(actual);
        if (!a.equals(b)) throw new AssertionError("Block entities differ: " + a + " versus " + b);
    }

    private static void compareActors(Path expected, Path actual) throws Exception {
        var a = actorColumns(expected);
        var b = actorColumns(actual);
        if (!a.equals(b)) throw new AssertionError("Bedrock actor payloads or column membership differ");
    }

    private static Map<String, List<String>> actorColumns(Path database) throws Exception {
        var columns = new TreeMap<String, List<String>>();
        var references = new HashSet<String>();
        var hex = HexFormat.of();
        var digp = "digp".getBytes(java.nio.charset.StandardCharsets.US_ASCII);
        var actorPrefix = "actorprefix".getBytes(java.nio.charset.StandardCharsets.US_ASCII);
        try (var db = new Iq80DBFactory().open(database.toFile(), new Options().createIfMissing(false));
             var iterator = db.iterator()) {
            iterator.seek(digp);
            while (iterator.hasNext()) {
                var entry = iterator.next();
                if (!startsWith(entry.getKey(), digp)) break;
                var digest = entry.getValue();
                if (digest.length % 8 != 0) throw new AssertionError("Incomplete actor reference");
                var records = new ArrayList<String>(digest.length / 8);
                for (int i = 0; i < digest.length; i += 8) {
                    var key = Arrays.copyOf(actorPrefix, actorPrefix.length + 8);
                    System.arraycopy(digest, i, key, actorPrefix.length, 8);
                    references.add(hex.formatHex(key));
                    var bytes = db.get(key);
                    if (bytes == null) throw new AssertionError("Missing referenced actor");
                    var actor = Tag.readBedrockNBT(bytes);
                    // Chunker assigns actor IDs in thread completion order.
                    actor.getLong("UniqueID");
                    actor.remove("UniqueID");
                    records.add(hex.formatHex(Tag.writeBedrockNBT(actor)));
                }
                records.sort(String::compareTo);
                columns.put(hex.formatHex(entry.getKey()), records);
            }
            iterator.seek(actorPrefix);
            int stored = 0;
            while (iterator.hasNext() && startsWith(iterator.next().getKey(), actorPrefix)) stored++;
            if (stored != references.size()) throw new AssertionError("Unreferenced Bedrock actors");
        }
        return columns;
    }

    private static boolean startsWith(byte[] key, byte[] prefix) {
        return key.length >= prefix.length && Arrays.equals(key, 0, prefix.length, prefix, 0, prefix.length);
    }

    private static void dumpDatabase(Path dbPath, Path output) throws Exception {
        var options = new Options().createIfMissing(false);
        try (var db = new Iq80DBFactory().open(dbPath.toFile(), options);
             var iterator = db.iterator(new ReadOptions().verifyChecksums(true).fillCache(false));
             var stream = new DataOutputStream(new BufferedOutputStream(Files.newOutputStream(output)))) {
            while (iterator.hasNext()) {
                var entry = iterator.next();
                stream.writeInt(Integer.reverseBytes(entry.getValue().length));
                stream.writeByte(entry.getKey().length);
                stream.write(entry.getKey());
                stream.write(entry.getValue());
            }
        }
    }

    private static BedrockLevelWriter bedrockWriter(Path output, int protocol) {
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
        return BedrockEncoders.getNearestEncoder(target).writerConstructor()
                .construct(output.toFile(), target.getVersion(), CONVERTER);
    }

    private static void writeSettings(BedrockLevelWriter writer, ChunkerLevel level) throws Exception {
        var method = BedrockLevelWriter.class.getDeclaredMethod("writeLevelSettings", ChunkerLevel.class);
        method.setAccessible(true);
        method.invoke(writer, level);
    }
}
