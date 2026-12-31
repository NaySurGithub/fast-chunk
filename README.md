# Fast-chunk

Fast-chunk is based on Hive Games' MIT-licensed Chunker 1.22.1. The repository
keeps Chunker's conversion formats and settings, along with the optimized
compatibility engine and the C++ port of Java-to-Bedrock conversion.

### Native Java to Bedrock

The native command writes a Bedrock world directory with `level.dat` and
zlib-compressed LevelDB. It uses versioned block palettes in the Overworld,
Nether, and End, and supports generated block entities such as note blocks and
flower pots. It converts Nether portal links, End gateways, End portals, beds,
signs, hanging signs, skulls, and decorated banners and shields. Supported
functional blocks include command blocks, comparators, brewing stands, beacons,
campfires, jukeboxes, lecterns, shelves, chiseled bookshelves, structure blocks,
jigsaws, decorated pots, spawners, trial spawners, vaults, crafters, hives,
copper golem statues, creaking hearts, potent sulfur and brushable blocks. Hive block data follows
Chunker 1.22.1, which omits
occupants.
Container support includes double and trapped chests, Ender
chests, shulker boxes, barrels, hoppers, dispensers, droppers and furnaces.
Inventory items retain books in lecterns, records in jukeboxes, spawn
settings in spawners, and text on signs and hanging signs when Chunker writes
those fields to the target release. Command blocks and beacons retain their
settings, while furnace and brewing stand items retain their inventories
and timers. Hive and bee nest items follow Chunker's target-specific tag
and downgrade behavior, including the omission of bees. Inventory conversion
also retains comparator output, structure settings, jigsaw settings, and
crafter inventories and disabled slots where the target writes them. When the target has no crafter item, Fast-chunk
omits the stack and reports its inventory contents in the missing-item
diagnostic. It
preserves custom names on enchanting-table items and handles sculk block
entity tags, including missing-item diagnostics on older Bedrock releases.
Item metadata that Chunker ignores, such as fish bucket entity data and
arbitrary plugin tags, is ignored by the native converter as well.

The converter also handles player position, equipment, books, item names,
lore, dye colors, durability, enchantments, repair costs, potions, tipped
arrows, armor trims, goat horns, fireworks and suspicious stew. It streams
saved maps one file at a time and links
ordinary filled maps in containers and frames to their saved images. It
supports paintings, item frames, glow item frames and cushions.
Java 26.x worlds use namespaced dimension folders and separate files for
settings, players and maps. Explorer maps keep their Bedrock item variant and
saved map link. Java 26.4 block-scale biomes keep their original palette when
written to Bedrock. Java 1.17 Caves & Cliffs datapacks preserve negative subchunk
heights on compatible Bedrock targets.

The world parity tests cover these version pairs.

| Java source | Bedrock target |
| --- | --- |
| Every Java release supported by Chunker from 1.8.8 through 26.4 | every Bedrock release supported by Chunker from 1.12.0 through 1.26.70 |
| 1.12.1 with numeric block and inventory remapping | 1.12.0, 1.13.0, 1.17.30, 1.18.30, 1.20.80, 1.26.70 |
| 1.12.2, 1.16.5, 1.20.5 | 1.12.0, 1.17.30 and 1.18.30, respectively, with complete worlds |
| 1.17.1 with the Caves & Cliffs datapack | 1.17.0, 1.17.30, 1.20.80 |

The parity suite also converts the repository's complete Java 1.12.2, 1.15.2,
1.16.5, 1.19.4 and 1.20.5 integration worlds. It compares block, item and other
stable LevelDB records byte for byte, and compares each column's actor payloads
after normalizing the IDs allocated in Chunker's thread completion order.
The level metadata comparison ignores the conversion timestamp.

Fast-chunk uses the source version's block entity registry to omit unknown
entries and report the same missing identifiers as Chunker. Container
inventories and sign text left behind by a world editor are retained when
Chunker writes them under a different, non-air block. Compatible Anvil chunks
copied from another Java release use the world's resolver, matching Chunker. If the Bedrock
target lacks a block, Fast-chunk reproduces Chunker's replacement block
and diagnostic when writing the palette. The native converter also identifies unsupported version pairs and recognized block
entities that still require the compatibility engine. The
optimized compatibility engine retains the wider Chunker format set and all
other conversion directions.

The terrain stage covers block palettes, liquid layers, biome palettes, and
heightmaps. It streams one column at a time and uses
[Falcon-MC LevelDB](https://github.com/Falcon-MC/leveldb) for Bedrock raw zlib
compression. The native executable loads versioned conversion tables without
starting a JVM. Remapping a vanilla block to a custom identifier keeps
Chunker's serialized state order even when property names collide, and
preserves the liquid layer on waterlogged blocks.

```sh
java -cp /path/to/chunker-cli-1.22.1.jar native/tests/TerrainReference.java \
  mappings cli/data/java/1.19.4/blocks.json terrain.fcb
java -cp /path/to/chunker-cli-1.22.1.jar native/tests/WorldReference.java \
  rules level.nbt cli/data/java/1.19.4/items.json
native/build/fast-chunk-native java-bedrock-world /path/to/java-world terrain.fcb level.nbt /path/to/output
python3 native/tests/world_parity.py native/build/fast-chunk-native /path/to/chunker-cli-1.22.1.jar --matrix
```

The two table generators accept a Java DataVersion and a Bedrock network
protocol as their final arguments. For example, use the reports under
`cli/data/java/1.21.8` with `4440 2259` to generate both tables for Java 1.21.8
to Bedrock 1.26.70. Use the same version pair for both tables. Pass `11400`, `11420` or `11620`
for Bedrock 1.14.0, 1.14.20 or 1.16.20 respectively. The protocol numbers shared
by those releases select 1.14.30 and 1.16.40.

The diagnostic `java-bedrock-terrain` command streams LevelDB records before
world transforms. Each record contains a little-endian 32-bit value length, a
one-byte key length, the raw key, and the value. Treat a stream from a failed
command as incomplete.

### Performance

These are macOS measurements. RSS is the peak resident memory of the measured
process. Benchmarks used the same input for each pair.

| Workload | Chunker 1.22.1 | Fast-chunk | Measured change |
| --- | ---: | ---: | ---: |
| Extract a 96 MiB world ZIP | 1.78 s · 401 MiB RSS | 0.95 s · 1.8 MiB RSS | 1.9× faster · 99.6% lower RSS |
| Convert Java to Bedrock, 36 regions, 1 GiB Java heap | 1,177 MiB RSS | 648 MiB RSS | 45% lower RSS |
| Convert Java to Bedrock, 36 regions, 192 MiB Java heap | Out of memory | Completed · 324 MiB RSS | Completed within the same heap limit |
| Convert 9,216 columns across 36 regions, Java 1.19.4 to Bedrock 1.20.80 | 1.69 s · 475.0 MiB RSS | 1.12 s · 26.9 MiB RSS | 1.5× faster · 94% lower RSS |
| Convert 9,216 columns across 36 regions, Java 1.21.8 to Bedrock 1.26.70 | 1.73 s · 415.3 MiB RSS | 1.15 s · 26.7 MiB RSS | 1.5× faster · 94% lower RSS |
| Convert the same terrain with 512 saved maps and 512 item frames | 2.30 s · 508.4 MiB RSS | 1.56 s · 49.5 MiB RSS | 1.5× faster · 90% lower RSS |
| Convert the same terrain with 512 explorer maps in item frames | 2.15 s · 523.8 MiB RSS | 0.82 s · 59.4 MiB RSS | 2.6× faster · 89% lower RSS |
| Convert the same terrain with 9,216 full chests and 248,832 item stacks | 2.45 s · 512.4 MiB RSS | 1.71 s · 31.8 MiB RSS | 1.4× faster · 94% lower RSS |
| Convert 9,216 full chests and 248,832 item stacks with item remapping and full compaction | 3.01 s · 472.0 MiB RSS | 2.59 s · 39.6 MiB RSS | 1.16× faster · 92% lower RSS |
| Convert 9,216 columns with block-scale biomes, Java 26.4 to Bedrock 1.26.70 | 2.34 s · 683.1 MiB RSS | 1.77 s · 29.3 MiB RSS | 1.3× faster · 96% lower RSS |
| Convert 2,439 original Anvil columns with 584 block entities from Java 1.19.4 to Bedrock 1.20.80 | 1.54 s · 384.8 MiB RSS | 0.51 s · 29.3 MiB RSS | 3.0× faster · 92% lower RSS |
| Convert 1,458 original Anvil columns with signs, decorated pots and spawners from Java 1.20.5 to Bedrock 1.26.70 | 1.30 s · 354.2 MiB RSS | 0.29 s · 30.7 MiB RSS | 4.5× faster · 91% lower RSS |
| Convert 1,024 Java 26.4 columns with newer blocks to Bedrock 1.20.80 with full compaction | 0.69 s · 278.4 MiB RSS | 0.22 s · 33.9 MiB RSS | 3.14× faster · 88% lower RSS |
| Convert 1,024 Java 26.4 chests with unavailable items to Bedrock 1.20.80 with full compaction | 0.78 s · 306.0 MiB RSS | 0.22 s · 33.5 MiB RSS | 3.55× faster · 89% lower RSS |
| Convert 1,024 Java 26.4 chests with unknown potion and horn names and unavailable armor trims to Bedrock 1.20.80 with full compaction | 1.02 s · 302.8 MiB RSS | 0.27 s · 32.4 MiB RSS | 3.78× faster · 89% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 enchanted tools to Bedrock 1.20.80 with full compaction | 0.89 s · 308.8 MiB RSS | 0.29 s · 32.8 MiB RSS | 3.07× faster · 89% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 Adventure items to Bedrock 1.20.80 with full compaction | 0.91 s · 408.2 MiB RSS | 0.28 s · 32.7 MiB RSS | 3.25× faster · 92% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 lodestone compasses to Bedrock 1.20.80 with full compaction | 1.34 s · 413.6 MiB RSS | 0.22 s · 33.4 MiB RSS | 6.09× faster · 92% lower RSS |
| Convert 1,024 Java 1.20.5 chests with 14,336 decorated pots and 13,312 apple stacks to Bedrock 1.14.30 with full compaction | 0.78 s · 287.8 MiB RSS | 0.11 s · 17.5 MiB RSS | 7.09× faster · 94% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 shelves and 55,296 nested item stacks to Bedrock 1.26.70 with full compaction | 1.01 s · 412.0 MiB RSS | 0.34 s · 33.4 MiB RSS | 2.97× faster · 92% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 campfires and 55,296 cooking item stacks to Bedrock 1.26.70 with full compaction | 1.10 s · 420.0 MiB RSS | 0.45 s · 33.3 MiB RSS | 2.44× faster · 92% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 loaded crafters to Bedrock 1.12.0 with full compaction | 0.78 s · 317.6 MiB RSS | 0.18 s · 22.1 MiB RSS | 4.33× faster · 93% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 cod buckets carrying entity and plugin metadata to Bedrock 1.26.70 with full compaction | 0.88 s · 294.2 MiB RSS | 0.18 s · 33.1 MiB RSS | 4.89× faster · 89% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 hives and bee nests to Bedrock 1.26.70 with full compaction | 0.90 s · 310.8 MiB RSS | 0.31 s · 33.3 MiB RSS | 2.90× faster · 89% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 stacks remapped to beds and skulls using typed states, with full compaction | 1.26 s · 320.3 MiB RSS | 0.20 s · 35.0 MiB RSS | 6.30× faster · 89% lower RSS |
| Merge two Java 26.4 dimensions containing the same 1,024 columns into one Bedrock 1.26.70 dimension, with full compaction | 1.48 s · 399.0 MiB RSS | 0.40 s · 34.8 MiB RSS | 3.70× faster · 91% lower RSS |
| Convert 1,024 Java 26.4 chests with 27,648 spawn eggs with entity overrides to Bedrock 1.26.70 with full compaction | 0.79 s · 313.0 MiB RSS | 0.23 s · 33.4 MiB RSS | 3.43× faster · 89% lower RSS |
| Convert 1,024 Java 1.8.8 chests with 27,648 numeric potion stacks to Bedrock 1.20.80 with full compaction | 0.89 s · 305.5 MiB RSS | 0.23 s · 25.4 MiB RSS | 3.87× faster · 92% lower RSS |
| Convert 1,024 columns with typed custom blocks and waterlogging with full compaction | 0.88 s · 284.4 MiB RSS | 0.15 s · 30.4 MiB RSS | 5.87× faster · 89% lower RSS |
| Convert 1,024 chests holding 9,216 shulker boxes and 82,944 nested item stacks with full compaction | 0.89 s · 389.2 MiB RSS | 0.30 s · 28.3 MiB RSS | 2.97× faster · 93% lower RSS |
| Convert 1,024 chests holding 27,648 shulker boxes and 248,832 nested item stacks with full compaction | 1.21 s · 619.7 MiB RSS | 0.61 s · 29.2 MiB RSS | 1.98× faster · 95% lower RSS |
| Convert the complete Java 1.12.2 integration world to Bedrock 1.20.80 | 1.41 s · 409.0 MiB RSS | 0.79 s · 29.7 MiB RSS | 1.8× faster · 93% lower RSS |
| Convert the complete Java 1.12.2 integration world to Bedrock 1.20.80 with numeric block remapping and full compaction | 1.63 s · 593.8 MiB RSS | 1.11 s · 34.8 MiB RSS | 1.47× faster · 94% lower RSS |
| Convert the complete Java 1.15.2 integration world to Bedrock 1.20.80 | 0.91 s · 343.6 MiB RSS | 0.17 s · 23.5 MiB RSS | 5.4× faster · 93% lower RSS |
| Convert the complete Java 1.16.5 integration world to Bedrock 1.20.80 | 1.02 s · 348.2 MiB RSS | 0.28 s · 26.0 MiB RSS | 3.6× faster · 93% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.12.0 | 1.40 s · 371.3 MiB RSS | 0.36 s · 25.5 MiB RSS | 3.9× faster · 93% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.17.30 | 1.83 s · 453.0 MiB RSS | 0.59 s · 32.0 MiB RSS | 3.1× faster · 93% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.18.30 | 1.83 s · 433.1 MiB RSS | 0.57 s · 32.2 MiB RSS | 3.2× faster · 93% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.20.80 | 1.74 s · 389.3 MiB RSS | 0.55 s · 31.3 MiB RSS | 3.2× faster · 92% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.20.80 with full compaction | 4.02 s · 392.7 MiB RSS | 0.93 s · 33.5 MiB RSS | 4.3× faster · 91% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.20.80 with dimension and biome remapping, pruning, and edited world settings | 1.94 s · 430.3 MiB RSS | 0.72 s · 32.6 MiB RSS | 2.7× faster · 92% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.20.80 with block remapping and item conversion disabled | 1.95 s · 425.5 MiB RSS | 0.74 s · 32.9 MiB RSS | 2.6× faster · 92% lower RSS |
| Convert 1,024 Java 1.19.4 columns with colliding custom block state names to Bedrock 1.26.70 with full compaction | 0.82 s · 285.3 MiB RSS | 0.18 s · 34.9 MiB RSS | 4.56× faster · 88% lower RSS |
| Convert the complete Java 1.19.4 integration world to Bedrock 1.20.80 with vanilla state remapping and item conversion disabled | 3.50 s · 394.0 MiB RSS | 0.85 s · 40.2 MiB RSS | 4.1× faster · 90% lower RSS |
| Convert the complete Java 1.20.5 integration world to Bedrock 1.26.70 | 1.43 s · 382.2 MiB RSS | 0.40 s · 32.3 MiB RSS | 3.6× faster · 92% lower RSS |

The heap-limit tests used the optimized compatibility engine. Native world
measurements include process startup. The 9,216-column benchmarks use synthetic
terrain. The map benchmarks include two frames per column in one region. The
inventory benchmark uses one 27-slot chest per column and reports the median of
three runs per engine. The item remapping test replaces tools, food and
planks in the same chests. The downgrade test uses 1,024 chests
with 27 stacks each and reports the median of three runs. All LevelDB records
and missing-item diagnostics matched. The item-property benchmark uses the
same chest count and reports the median of three runs. All LevelDB records
and property warnings matched. The enchanted inventory benchmark uses three
enchantments per tool and also reports the median of three byte-matched runs.
The Adventure inventory benchmark uses three block identifiers per restriction
list and compares the warning about the unknown block alongside the LevelDB records.
The lodestone benchmark shares 27 positions across all chests. It compares
both the compass items and their position-tracking records.
The decorated-pot downgrade benchmark compares every LevelDB key and value
over three runs, along with missing-item warnings after normalizing the JVM hash.
The shelf benchmark compares every LevelDB key and value over three runs with
two occupied positions per shelf.
The hive benchmark also compares every LevelDB key and value over three runs.
The typed inventory remapping benchmark uses Bedrock 1.26.70 and compares
every LevelDB key and value over three runs.
The dimension merge benchmark compares all LevelDB keys and values over three
runs with identical source columns.
The spawn egg benchmark compares every LevelDB key and value over three runs
with vanilla and custom entity overrides.
For the same spawn egg workload, six alternating runs per profile format
produced identical LevelDB records. Median native time was 0.307 s with
uncompressed level rules and 0.282 s with compressed rules. Peak RSS medians
were 33.3 MiB and 33.7 MiB, respectively.
The numeric potion benchmark uses the compressed release table. An exhaustive
fixture separately checked all 65,536 possible Java 1.8.8 potion metadata values
against the Bedrock 1.12.0 and 1.20.80 writers.
The numeric block remapping benchmark uses the
median of three runs and compares 37,041 records with actor IDs normalized.
The nested inventory benchmark uses Java 1.21.2 and Bedrock 1.26.70. Each
shulker box contains five stacks and a bundle with three more stacks. The
chests hold nine and 27 shulker boxes, respectively. The table reports the
median of three runs with full compaction. The custom
block benchmark also uses these source and target versions and measures
4,194,304 block positions across three runs. The synthetic
benchmarks and version-matrix fixture matched Chunker's LevelDB keys and
values. Across the benchmark worlds, `level.dat` matched after excluding
the conversion timestamp. The
physical layout of the LevelDB files depends on batching and compaction.
Fast-chunk traverses Nether portal POI regions in coordinate order. Chunker's
asynchronous reads can reorder portal records or split a wide portal across
multiple entries. The multi-portal parity test compares complete entries
independently of their order. Fast-chunk
uses zlib's fastest raw DEFLATE setting for Bedrock writes. On the block-scale
biome benchmark, the LevelDB tables occupied 13.5 MiB with Fast-chunk and 2.9 MiB
with Chunker.

The original Anvil benchmarks use full terrain columns from the repository's
Java integration fixtures. The 1.19.4 sample includes 330 banners, 169 beds
and 85 shulker boxes. The 1.20.5 sample includes 330 signs, 239 hanging signs,
21 decorated pots and four spawners.
Both engines used the same test metadata and terrain payloads. Wall time and
peak RSS are medians of three runs per engine. All 75,609 LevelDB keys and values
matched byte for byte on the 1.19.4 sample, as did all 46,657 on the 1.20.5 sample.
The complete worlds contain 37,041, 13,136, 14,784, 83,160 and 52,373 LevelDB
records for Java 1.12.2, 1.15.2, 1.16.5, 1.19.4 and 1.20.5, respectively. Their
stable keys and values matched byte for byte, and their actors matched within
each column after normalizing the IDs affected by Chunker's parallel scheduling.
The same complete Java 1.19.4 world matched all 53,610 and 80,411 LevelDB records
byte for byte when targeting Bedrock 1.12.0 and 1.17.30. It matched 83,160
records when targeting Bedrock 1.18.30 after normalizing actor IDs. The full
compaction benchmark uses the same native conversion command as the desktop
app, excluding archive extraction and creation. It reports medians of three
runs per engine, with JDK 17 and a 384 MiB heap for the Chunker reference. The
advanced settings benchmark also uses full compaction. All 80,411 stable LevelDB
records matched, and the actors matched after normalizing their IDs. The block
remapping benchmark uses the same world and full compaction. It replaces grass
blocks with a custom block and stone with diamond blocks. The vanilla state
benchmark replaces oak logs with stripped spruce logs and oak slabs with
mangrove slabs, preserving log axes, slab positions and liquid layers.
The desktop conversion tests also compare missing identifier diagnostics with
Chunker on the complete Java 1.12.2, 1.16.5, 1.19.4 and 1.20.5 worlds.

### Import a schematic

In the graphical application, click **Select archive or schematic**, pick the
`.schem` or `.schematic` file, then choose a Java or Bedrock output version.

Pass a `.schem` or `.schematic` file to `--inputDirectory` (or `-i`).
Fast-chunk supports Sponge versions 2 and 3 with Java 1.13 or newer block
states, and MCEdit `.schematic` files from older versions of MCEdit and
WorldEdit, whose numeric block IDs are read as Java 1.12.2. It places the
selection at the origin of a new creative void world. The file's paste offset
is ignored for standalone world creation.

The import is written in C++. It reads the file as a stream and unpacks it into
a temporary Java world of the release it was saved with. That world is then
converted like any other: natively to Bedrock, and through the compatibility
engine to another Java version. Memory follows the detail of the build and not
its volume, so unpacking 256 million blocks takes about 70 MiB. Earlier releases
kept the whole build in the Java heap and ran out of memory.

| Schematic to Bedrock 1.20.80 | Java import (1.2.0) | Native import |
| --- | ---: | ---: |
| MCEdit `.schematic`, 1.1 million blocks besides air | 1.25 s · 250 MiB RSS | 0.30 s · 18 MiB RSS |
| Sponge `.schem`, 1.20.1 build with 0.4 million blocks besides air | 1.64 s · 317 MiB RSS | 0.27 s · 19 MiB RSS |
| Sponge `.schem`, 1000 × 256 × 1000 synthetic blocks | Out of memory with a 512 MiB heap | 7.2 s · 151 MiB RSS |

Builds over 256 blocks high need an output version from 1.18 onwards.
`fast-chunk schematic <file> <world>` only unpacks the file.

```sh
fast-chunk -i "Build.schem" -f JAVA_1_19_4 -o "Java World"
fast-chunk -i "Build.schem" -f BEDROCK_1_20_80 -o "Bedrock World"
```

See the [Sponge schematic specification](https://github.com/SpongePowered/Schematic-Specification)
for the supported file layout.

### Portable CLI releases

Download the ZIP for Windows x64 or the tar.gz archive for Linux x64 and
macOS (Apple Silicon or Intel) from the
[Fast-chunk releases](https://github.com/NaySurGithub/fast-chunk/releases).
Extract the archive and run `fast-chunk.exe` on Windows or `./fast-chunk`
on Linux and macOS with the usual Chunker arguments. No Java
installation is needed.

```powershell
.\fast-chunk.exe -i "C:\Worlds\Java" -f BEDROCK_1_20_80 -o "C:\Worlds\Bedrock"
```

```sh
./fast-chunk -i "/path/to/Java world" -f BEDROCK_1_20_80 -o "/path/to/Bedrock world"
```

The launcher selects C++ for the bundled Java-to-Bedrock conversion tables. The native
path accepts the usual `--converterSettings`, `--worldSettings`, `--dimensionRegistry`,
`--dimensionMappings`, `--biomeMappings`, and `--pruning` switches with either
inline JSON or a settings file. It also reads the `mapConversion`,
`lootTableConversion`, `itemConversion`, `blockConnections`,
`customIdentifiers` and `discardEmptyChunks` options from
`converter_settings.chunker.json`. The native path also reads saved dimension
definitions, dimension and biome mappings, chunk pruning rules, and world settings
such as the seed, difficulty, generator, permissions, and release-specific
experiments. An explicit switch overrides the corresponding settings file in the
world. Maps and portals follow their mapped dimensions. The Bedrock dimension
name table preserves Chunker's entry order when custom dimension names collide
in the registry. A custom definition can also replace a built-in dimension.
Pruning selects columns in their source dimension. If two input dimensions
write the same output column, the native converter preserves distinct subchunks
and writes matching records once. The launcher uses the compatibility engine
if both sources produce different bytes for the same key. Supported block mappings work through
`--blockMappings` and embedded mapping files. The native converter applies typed
state rules for vanilla and custom blocks. Custom blocks retain their
typed states and liquid layer during ordinary conversion. Their inventory
items carry the source data value in the Bedrock block state. Disabling
custom identifiers produces the same fallback and diagnostics as Chunker.
Adventure item restrictions preserve the Bedrock block list order and the
warnings for missing block mappings.
Lodestone compasses preserve coordinates, dimensions, and tracking status in
Bedrock 1.16 and later. Fast-chunk reuses the same tracking handle for items
that share a target and tracking status. For older targets that lack these
compasses, its warning uses the dimension identifier in place of the JVM's
process-specific object identity.
Inventory remapping supports
Damage selectors, item variants and vanilla block states. For Java worlds that
store numeric block IDs, remapping uses the original identifier and metadata
and retains the transformed state of connected blocks. The converter reads
both numeric and named identifiers in legacy inventories. Remapping a stack
to a Bedrock bed or skull also resolves typed state aliases and honors
explicit `data` overrides. The native item
converter preserves nested bundles and inventories carried by shulker boxes,
chests, barrels, dispensers, droppers, and hoppers. When exporting Java 26.4
to Bedrock 1.20.50 or 1.20.80, it also reproduces Chunker's missing-item
and entity-type warnings for the tested newer items, spawn eggs, and
mob spawners. Java 1.12.2 exports to Bedrock 1.12.0 also reproduce warnings
for unavailable items with legacy metadata and for unrecognized numeric item
IDs. An explicit item remap can retain an otherwise unavailable item under
a supported identifier. The native converter applies Chunker's fallbacks for
unknown potion and horn names, retains stew effect warnings, and distinguishes
an unknown Java trim from a trim unavailable in the target Bedrock version.
When the target has no decorated-pot item, the native converter omits it and
reports its sherd identifiers in place of Chunker's JVM-specific object hash.
Shelf and chiseled bookshelf items preserve their positional inventories. On
targets without those items, the warning includes the occupied slots and item
identifiers. Campfire items preserve their cooking slots, cooking times, and
empty positions. The native reader also skips Java food, equipment, and other item
components that Chunker omits from its Bedrock output.
Generated flower-pot records also report missing plant mappings for older targets.
Spawn egg conversions resolve the entity set by Java's `EntityTag` or
`minecraft:entity_data`. They preserve custom entities when enabled and report
the same missing mappings when the source or target cannot resolve an entity.
Inventory heads with Java owner profiles produce the same skull item tags as
Chunker. Worlds with older chunks also keep Chunker's handling of renamed
blocks and items, old cauldron levels, and rails saved before they could hold water.
Vanilla remaps retain orientation, slab position and waterlogging according
to the target release. The converter loads those state rules on demand. The
bundled compatibility engine handles
other directions, version pairs and settings, with the repository's memory and
conversion improvements.

The [release workflow](.github/workflows/release.yml) packages the
application and the CLI, and verifies conversions with both engines on
each target. The [CI workflow](.github/workflows/ci.yml) compares native
output with the pinned Chunker 1.22.1 JAR.

Each archive includes `conversion-tables.bin`, a 24 MB file which covers all
3,953 pairs of 67 Java sources and 59 Bedrock targets. Most table entries only
depend on one of both versions, so the file stores one part per Java version and
one part per Bedrock version, and the converter joins the two parts it needs.
Archives up to 1.3.0 held a separate set of tables for every pair, which used
1.6 GiB. `fast-chunk pack-profiles <directory> <file>` builds the file from
generated tables, then compares every pair with its source.
Table generation reuses one JVM per Java source version at build time.

### Graphical application

The application is written in C++ and shows the React interface with the web engine
of the system: WebView2 on Windows, WebKit on macOS and WebKitGTK 4.1 on Linux. One
program is both the window and the converter. On Windows and Linux, the interface,
the conversion tables and the compiled engine are part of the same file.

A newer release is downloaded in the background, checked against its SHA-256
checksum and installed when the application closes. If the application's folder is
read-only, it stays at its version.

To build it, install CMake 3.24+, a C++20 compiler, Python 3 and GraalVM 25 alongside
the upstream requirements below, and `libwebkit2gtk-4.1-dev` on Debian or Ubuntu. Set
`JAVA_HOME` to a JDK and `GRAALVM_HOME` to GraalVM, then run:

```sh
./gradlew :app:build
```

The result is in `build/desktop-artifacts`. The build also runs
`native/tests/desktop_test.py`, which drives the application through the messages of
its interface. `native/tests/window_test.py` uses the real window on Windows and Linux.

The desktop session uses the C++ converter for available versions when it can
apply the selected settings. Both engines use the existing progress, cancellation
and world download flow. The conversion tables are generated from the CLI JAR at build
time and included in the desktop resources. Dimension remapping, custom
dimensions, biome remapping, pruning, and supported world settings use the same
path from the desktop settings.

The world settings and the map preview of Java worlds and schematics also come
from the C++ converter. `native/tests/preview_parity.py`
compares both with Chunker, down to every pixel, for each Java release since 1.18,
the older integration worlds and numeric worlds from 1.8.8 and 1.12.2.
Bedrock worlds still use the compatibility engine for these steps.

### Compiled engine

Bedrock input, conversions between Java versions and anything else which the C++
converter does not cover use Chunker's own code. GraalVM Native Image compiles it
ahead of time to one program of about 45 MB, so no Java runtime is bundled.
`native/tests/engine_parity.py` compares its worlds, warnings, settings and
previews with Chunker 1.22.1 in every direction.

| Conversion | Chunker 1.22.1 on Java 17 | Compiled engine |
| --- | ---: | ---: |
| Bedrock 1.20.80 to Java 1.20.5 | 1.64 s · 376 MiB RSS | 0.64 s · 196 MiB RSS |
| Bedrock 1.12 to Java 1.12.2 | 0.99 s · 283 MiB RSS | 0.33 s · 125 MiB RSS |
| Java 1.19.4 to Java 26.4 | 1.19 s · 284 MiB RSS | 0.43 s · 129 MiB RSS |
| Bedrock 1.18.30 to Bedrock 1.26.70 | 0.78 s · 308 MiB RSS | 0.33 s · 154 MiB RSS |

Set `GRAALVM_HOME` to a GraalVM 25 installation and run `./gradlew :cli:nativeEngine`
to build it. Classes used through reflection are listed in `cli/src/native-image`,
and `engine_parity.py --trace` updates that list.

The upstream CLI usage and list of supported formats follow.

# Chunker

**Convert Minecraft worlds between Java Edition and Bedrock Edition**

Chunker is a Java application which allows you to convert Java and Bedrock Minecraft worlds. It provides a simple
interface for converting worlds and allows you to upgrade and downgrade worlds between different versions of the
game.

Supported Formats:

- Bedrock
    - 1.12.0
    - 1.13.0
    - 1.14.0 - 1.14.60
    - 1.16.0 - 1.16.220
    - 1.17.0 - 1.17.40
    - 1.18.0 - 1.18.30
    - 1.19.0 - 1.19.80
    - 1.20.0 - 1.20.80
    - 1.21.0 - 1.21.130
    - 1.26.0 - 1.26.70
- Java
    - 1.8.8
    - 1.9.0 - 1.9.3
    - 1.10.0 - 1.10.2
    - 1.11.0 - 1.11.2
    - 1.12.0 - 1.12.2
    - 1.13.0 - 1.13.2
    - 1.14.0 - 1.14.4
    - 1.15.0 - 1.15.2
    - 1.16.0 - 1.16.5
    - 1.17.0 - 1.17.1
    - 1.18.0 - 1.18.2
    - 1.19.0 - 1.19.4
    - 1.20.0 - 1.20.6
    - 1.21.0 - 1.21.11
    - 26.1 - 26.4

**Microsoft Creator Docs:**
https://learn.microsoft.com/en-us/minecraft/creator/documents/chunkeroverview?view=minecraft-bedrock-stable

App Usage
--------

You can find pre-built copies of Chunker in the [releases section](https://github.com/HiveGamesOSS/Chunker/releases).
Otherwise, see the building section on how to build Chunker yourself.

Download the appropriate version of the application depending on your operating system and then you will be able to run
the graphical application.

Chunker defaults to a maximum of 75% of available memory, you can customise this by specifying the amount when launching
Chunker e.g. `Chunker.exe -Xmx8G` for 8 gigabytes.

Fast-chunk forwards `-Xmx` and `-Xms` to its engine, and `-D` properties from `--java-options="..."`. Other JVM options no longer apply.

CLI Usage
--------

**Requirements**

- Java 17 or higher

You can find pre-built copies of Chunker in the [releases section](https://github.com/HiveGamesOSS/Chunker/releases).
Otherwise, see the building section on how to build Chunker yourself.

Chunker can be run as a command-line application or as a UI, to use Chunker as a command line application run it as so:

`java -jar chunker-cli-VERSION.jar -i "my_world" -f BEDROCK_1_20_80 -o output`

The following parameters are required:

- `-i` / `--inputDirectory` - the path relative to the application which should be used as the input directory.
- `-o` / `--outputDirectory` - the path relative to the application which should be used as the output directory.
- `-f` / `--outputFormat` - the output format to convert the world to in the form `EDITION_X_Y_Z`,
  e.g. `JAVA_1_20_5`, `JAVA_1_20`, `BEDROCK_1_19_30`, `INPUT` to match the input version.

Additionally, the following parameters are supported:

- `-m` / `--blockMappings` - a path to a json file or a json object containing block mappings.
- `-s` / `--worldSettings` - a path to a json file or a json object containing world settings.
- `-p` / `--pruning` - a path to a json file or a json object containing pruning settings.
- `-c` / `--converterSettings` - a path to a json file or a json object containing converter settings.
- `-r` / `--dimensionRegistry` - a path to a json file or a json object containing custom dimension definitions.
- `-d` / `--dimensionMappings` - a path to a json file or a json object containing dimension mappings.
- `-b` / `--biomeMappings` - a path to a json file or a json object containing biome mappings.
- `-k` / `--keepOriginalNBT` - indicates that NBT should be copied from the input to output where processed by Chunker,
  this is only supported where the output format is the same as the input and for optimal results you will want to copy
  the input world to the output folder prior to conversion.

You can export settings for your world by using the web interface on `https://chunker.app` through the Advanced
Settings -> Converter Settings tab, the CLI also supports preloading settings from the input directory.

You can also get Chunker to list available formats by providing an incorrect input,
e.g. `java -jar chunker-VERSION.jar -f ?`.

Building
--------

**Requirements**

- Git
- Java 17 or higher
- Gradle (Optional)

**Note:** Chunker is split into `app` and `cli`, the app provides the interface of the graphical application and the cli
is a pure java application which can be used for conversion / integrating conversion.

**Steps**

1. Clone this repository via `git clone git://github.com/HiveGamesOSS/Chunker.git`.
2. Build the project via `./gradlew build`.
3. Obtain the CLI jar from `build/libs/` and the graphical application from `build/desktop-artifacts/`.

Chunker also uses its own fork of a Java LevelDB implementation, https://github.com/HiveGamesOSS/leveldb-mcpe-java/.

Testing
--------

Chunker attempts to do automated testing where possible to validate data, an example of this is block identifiers are
validated against the palette of the Bedrock and Java, this allows issues with faulty mappings to be identified in the
build process. You can skip tests in the build process by appending `-x test` to the `./gradlew build` command.

Some tests have been excluded from the default test suite marked with the "LongRunning" tag, this is because they can
take several minutes to fully complete.


Currently unsupported features
--------
The following features do not convert (or have limited conversion) when using Chunker:

- Entities (excluding paintings / item frames).
- Structure data (e.g. Villages / Strongholds).

License and Legal
--------

The project is MIT licensed you can find details in the [LICENSE](LICENSE).

This project is maintained by Hive Games. This project receives funding from Mojang Studios. Mojang Studios and it's
parent company Microsoft assume no responsibility for the contents of this project.

We're hiring!
--------

Join Hive Games, the company that maintains Chunker, 'The Hive' Minecraft featured server, and more!
[Check out our hiring page.](https://jobs.playhive.com/software-engineer-java-186860/)
