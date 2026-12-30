"""Compare native world conversion profiles and Falcon LevelDB output against Chunker."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import nullcontext
import gzip
import json
import os
from pathlib import Path
import re
from shutil import copyfile
import struct
import subprocess
from tempfile import TemporaryDirectory
import time
from zipfile import ZipFile
import zlib

from terrain_parity import ROOT


MODERN_SOURCES = [
    ("26.4", 5128), ("26.3", 5023), ("26.2", 4903), ("26.1.2", 4790), ("26.1.1", 4788), ("26.1", 4786),
    ("1.21.11", 4671), ("1.21.10", 4556), ("1.21.9", 4554), ("1.21.8", 4440), ("1.21.7", 4438),
    ("1.21.6", 4435), ("1.21.5", 4325), ("1.21.4", 4189), ("1.21.3", 4082), ("1.21.2", 4080),
    ("1.21.1", 3955), ("1.21", 3953), ("1.20.6", 3839), ("1.20.5", 3837), ("1.20.4", 3700),
    ("1.20.3", 3698), ("1.20.2", 3578), ("1.20.1", 3465), ("1.20", 3463), ("1.19.4", 3337),
    ("1.19.3", 3218), ("1.19.2", 3120), ("1.19.1", 3117), ("1.19", 3105), ("1.18.2", 2975),
    ("1.18.1", 2865), ("1.18", 2860),
]
EARLY_SOURCES = [
    ("1.8.8", 0), ("1.9", 169), ("1.9.1", 175), ("1.9.2", 176), ("1.9.3", 183),
    ("1.9.4", 184), ("1.10", 510), ("1.10.1", 511), ("1.10.2", 512), ("1.11", 819),
    ("1.11.1", 921), ("1.11.2", 922), ("1.12", 1139), ("1.12.1", 1241),
]
FLATTENED_SOURCES = [
    ("1.13", 1519), ("1.13.1", 1628), ("1.13.2", 1631), ("1.14", 1952), ("1.14.1", 1957),
    ("1.14.2", 1963), ("1.14.3", 1968), ("1.14.4", 1976), ("1.15", 2225), ("1.15.1", 2227),
    ("1.15.2", 2230), ("1.16", 2566), ("1.16.1", 2567), ("1.16.2", 2578), ("1.16.3", 2580),
    ("1.16.4", 2584), ("1.16.5", 2586), ("1.17", 2724), ("1.17.1", 2730),
]
COMPLETE_OLDER_SOURCES = [("1.12.2", 1343), ("1.15.2", 2230), ("1.16.5", 2586), ("1.19.4", 3337)]
JAVA_PROFILE_SOURCES = [*EARLY_SOURCES, COMPLETE_OLDER_SOURCES[0], *FLATTENED_SOURCES, *MODERN_SOURCES]
LEGACY_TARGETS = [
    ("12", 361), ("13", 388), ("14", 11400), ("14.20", 11420), ("14.30", 389), ("14.60", 390),
    ("16", 407), ("16.20", 11620), ("16.40", 408), ("16.100", 419), ("16.200", 422),
    ("16.210", 428), ("16.220", 431), ("17", 440), ("17.10", 448), ("17.30", 465),
    ("17.40", 471), ("18", 475), ("18.10", 486), ("18.30", 503), ("19", 526),
    ("19.10", 534), ("19.20", 544), ("19.30", 554), ("19.40", 557), ("19.50", 560),
    ("19.60", 568), ("19.70", 575), ("19.80", 582), ("20", 588), ("20.10", 594),
    ("20.30", 618), ("20.40", 622), ("20.50", 630),
]


RECENT_BEDROCK_TARGETS = [
    ("21.0", 685), ("21.20", 712), ("21.30", 729), ("21.40", 748), ("21.50", 766), ("21.60", 776),
    ("21.70", 786), ("21.80", 800), ("21.90", 818), ("21.93", 819), ("21.100", 827), ("21.110", 843),
    ("21.120", 859), ("21.130", 898), ("26.0", 924), ("26.10", 944), ("26.20", 974), ("26.30", 1001),
    ("26.40", 2168), ("26.50", 2192), ("26.60", 2223), ("26.70", 2259),
]


BEDROCK_1_20_TARGETS = [("20.60", 649), ("20.70", 662), ("20.80", 671)]
ALL_BEDROCK_TARGETS = [*LEGACY_TARGETS, *BEDROCK_1_20_TARGETS, *RECENT_BEDROCK_TARGETS]
FULL_DESKTOP_MATRIX_SOURCES = {
    source for source, _ in JAVA_PROFILE_SOURCES if source not in ("1.19.4", "26.4")
}
DOWNGRADE_TARGETS = [("19.50", 560), ("19.70", 575), ("19.80", 582), ("20", 588),
                     ("20.40", 622), ("20.50", 630)]


def nbt_string(value):
    encoded = value.encode("utf-8")
    return struct.pack(">H", len(encoded)) + encoded


def tag(kind, name, payload):
    return bytes([kind]) + nbt_string(name) + payload


def integer(name, value):
    return tag(3, name, struct.pack(">i", value))


def text(name, value):
    return tag(8, name, nbt_string(value))


def modified_utf8_string(value):
    units = struct.iter_unpack(">H", value.encode("utf-16-be", "surrogatepass"))
    encoded = bytearray()
    for (unit,) in units:
        if 0 < unit < 0x80:
            encoded.append(unit)
        elif unit < 0x800:
            encoded.extend((0xC0 | (unit >> 6), 0x80 | (unit & 63)))
        else:
            encoded.extend((0xE0 | (unit >> 12), 0x80 | ((unit >> 6) & 63), 0x80 | (unit & 63)))
    return struct.pack(">H", len(encoded)) + encoded


def sign_fields(version):
    formatted = "{text:'Bonjour',color:'red',bold:TRUE,extra:[{text:' café 😀',italic:true}]}"
    numeric = "\ufeff" + r'["\uD83D\uDE00",null,{translate:"example.key"},-0,1e2]'
    plain = "Literal\0 with spaces"
    malformed = "{text:'Incomplete',}"
    if version < 3463:
        return [
            tag(8, f"Text{i}", modified_utf8_string(line))
            for i, line in enumerate((formatted, numeric, plain, malformed), 1)
        ] + [text("Color", "cyan"), tag(1, "GlowingText", b"\1")]
    if version < 4325:
        messages = sequence("messages", 8, *(modified_utf8_string(line)
                                            for line in (formatted, numeric, plain, malformed)))
    else:
        native_line = (text("text", "Bonjour"), text("color", "red"), tag(1, "bold", b"\1"),
                       sequence("extra", 10, tag(8, "text", modified_utf8_string(" café 😀"))
                                + tag(1, "italic", b"\1") + b"\0"))
        messages = sequence("messages", 10, b"".join(native_line) + b"\0",
                            tag(8, "", modified_utf8_string(numeric)) + b"\0",
                            tag(8, "text", modified_utf8_string(plain)) + b"\0",
                            tag(8, "", modified_utf8_string(malformed)) + b"\0")
    return [tag(1, "is_waxed", b"\1"),
            compound("front_text", messages, text("color", "cyan"), tag(1, "has_glowing_text", b"\1")),
            compound("back_text", sequence("messages", 8), text("color", "orange"),
                     tag(1, "has_glowing_text", b"\0"))]


def example_book(version, writable, slot=None):
    kind = "writable_book" if writable else "written_book"
    first = "{text:'Page 😀',color:'gold'}"
    second = "Second line"
    base = item(version, kind, 1, slot)[:-1]
    fields = []
    if version < 3837:
        fields.append(sequence("pages", 8, modified_utf8_string(first), modified_utf8_string(second)))
        if not writable:
            fields += [tag(8, "title", modified_utf8_string("Notes 📖")), text("author", "Reader"),
                       integer("generation", 1), tag(1, "resolved", b"\1")]
        return base + compound("tag", *fields) + b"\0"
    if not writable:
        fields += [compound("title", tag(8, "raw", modified_utf8_string("Notes 📖")), text("filtered", "Omitted")),
                   text("author", "Reader"), integer("generation", 1), tag(1, "resolved", b"\1")]
    page1 = tag(8, "raw", modified_utf8_string(first))
    if version >= 4325 and not writable:
        page1 = compound("raw", tag(8, "text", modified_utf8_string("Page 😀")), text("color", "gold"))
    fields.append(sequence("pages", 10, page1 + b"\0", text("raw", second) + b"\0"))
    return base + compound("components", compound("minecraft:" + kind + "_content", *fields)) + b"\0"


def utility_items(version):
    components = version >= 3837
    group = "components" if components else "tag"
    result = []

    def add(name, key, payload):
        result.append(item(version, name, 1, len(result))[:-1] + compound(group, payload(key)) + b"\0")

    if version >= 3120:
        for horn in ("ponder", "sing", "seek", "feel", "admire", "call", "yearn", "dream", "unknown"):
            add("goat_horn", "minecraft:instrument" if components else "instrument",
                lambda key: text(key, f"minecraft:{horn}_goat_horn"))
        if components:
            add("goat_horn", "minecraft:instrument", lambda key: compound(key, text("sound_event", "minecraft:item.goat_horn.sound.0")))
    for effects in (
        (("poison", 240),),
        (("regeneration", 160), ("unknown", 160)),
        (("night_vision", 1), ("night_vision", 100)),
        (("poison", 239), ("jump_boost", 120)),
    ):
        add("suspicious_stew", "minecraft:suspicious_stew_effects" if components else "effects",
            lambda key: sequence(key, 10, *(text("id", "minecraft:" + effect) + integer("duration", duration) + b"\0"
                                           for effect, duration in effects)))

    def rgb(name, colors):
        if version >= 4325:
            return sequence(name, 3, *(struct.pack(">i", color) for color in colors))
        return tag(11, name, struct.pack(f">I{len(colors)}i", len(colors), *colors))

    if components:
        explosion = text("shape", "burst") + rgb("colors", (0x123456, 0xEB8844)) + rgb("fade_colors", (0x5E7C16,))
        explosion += tag(1, "has_trail", b"\1") + tag(1, "has_twinkle", b"\1")
        add("firework_rocket", "minecraft:fireworks",
            lambda key: compound(key, tag(1, "flight_duration", b"\2"), sequence("explosions", 10, explosion + b"\0")))
        add("firework_star", "minecraft:firework_explosion", lambda key: compound(key))
        add("painting", "minecraft:entity_data", lambda key: compound(key, text("id", "minecraft:painting"),
                                                                     text("variant", "minecraft:aztec")))
    else:
        explosion = tag(1, "Type", b"\4") + rgb("Colors", (0x123456, 0xEB8844)) + rgb("FadeColors", (0x5E7C16,))
        explosion += tag(1, "Trail", b"\1") + tag(1, "Flicker", b"\1")
        add("firework_rocket", "Fireworks",
            lambda key: compound(key, tag(1, "Flight", b"\2"), sequence("Explosions", 10, explosion + b"\0")))
        add("firework_star", "Explosion", lambda key: compound(key))
        add("painting", "EntityTag", lambda key: compound(key, text("id", "minecraft:painting"),
                                                          text("variant", "minecraft:aztec")))
    if version >= 3463:
        sherds = ("brick", "angler_pottery_sherd", "arms_up_pottery_sherd", "brick")
        key = "minecraft:pot_decorations" if components else "sherds"
        decorations = (compound(key, *(compound(side, text("id", "minecraft:" + sherd))
                                       for side, sherd in zip(("back", "left", "right", "front"), sherds)))
                       if version >= 5023 else sequence(key, 8, *(nbt_string("minecraft:" + sherd) for sherd in sherds)))
        pot = item(version, "decorated_pot", 1, len(result))[:-1]
        contents = item(version, "apple", 2)[:-1]
        if components:
            container = sequence("minecraft:container", 10, integer("slot", 0) + compound("item", contents) + b"\0")
            result.append(pot + compound(group, decorations, container) + b"\0")
        else:
            result.append(pot + compound(group, compound("BlockEntityTag", decorations, compound("item", contents))) + b"\0")
    return sequence("Items", 10, *result)


def utility_blocks(version, name_key, biome):
    command = tag(8, "Command", modified_utf8_string("say Bonjour 😀")) + tag(1, "auto", b"\1")
    command += tag(1, "TrackOutput", b"\0") + text("CustomName", '{"text":"Commandes","bold":true}')
    effect = (text("primary_effect", "minecraft:jump_boost") + text("secondary_effect", "minecraft:regeneration")
              if version >= 3700 else integer("Primary", 8) + integer("Secondary", 10))
    brewing = sequence("Items", 10, item(version, "potion", 1, 0, potion="minecraft:water"),
                       item(version, "nether_wart", 1, 3), item(version, "blaze_powder", 1, 4))
    if version >= 5023:
        brewing += integer("BrewTime", 92) + integer("Fuel", 17) + integer("total_fuel", 35)
    else:
        brewing += tag(2, "BrewTime", struct.pack(">h", 92)) + tag(1, "Fuel", b"\x11")
    campfire = sequence("Items", 10, item(version, "potato", 1, 0), item(version, "porkchop", 1, 3))
    campfire += tag(11, "CookingTimes", struct.pack(">Iiiii", 4, 73, 1, 2, 19))
    first = [
        ("command_block", "command_block", command),
        ("chain_command_block", "command_block", b""),
        ("repeating_command_block", "command_block", b""),
        ("comparator", "comparator", integer("OutputSignal", 11)),
        ("beacon", "beacon", effect),
        ("brewing_stand", "brewing_stand", brewing),
        ("campfire", "campfire", campfire),
        ("soul_campfire", "campfire", b""),
        ("jukebox", "jukebox", compound("RecordItem", item(version, "music_disc_cat", 1)[:-1])),
        ("daylight_detector", "daylight_detector", b""),
        ("conduit", "conduit", b""),
        ("enchanting_table", "enchanting_table", text("CustomName", '{"text":"Enchantements","color":"blue"}')),
        ("sculk_sensor", "sculk_sensor", b""),
        ("lectern", "lectern", integer("Page", 3) + compound("Book", example_book(version, False)[:-1])),
        ("lectern", "lectern", b""),
    ]
    occupant = (compound("EntityData", text("id", "minecraft:bee")) + integer("TicksInHive", 35)
                if version < 3837 else compound("entity_data", text("id", "minecraft:bee"))
                + integer("ticks_in_hive", 35)) + b"\0"
    second = [
        ("barrel", "barrel", utility_items(version)),
        ("beehive", "beehive", sequence("Bees" if version < 3837 else "bees", 10, occupant)),
        ("bee_nest", "beehive", b""),
        ("spawner", "mob_spawner", tag(2, "Delay", struct.pack(">h", -1))
         + compound("SpawnData", compound("entity", text("id", "zombie")))),
        ("spawner", "mob_spawner", compound("SpawnData", text("id", "minecraft:zombified_piglin"))),
        ("spawner", "mob_spawner", compound("SpawnData", compound("entity", text("id", "custom:unknown")))),
        ("structure_block", "structure_block", text("name", "fast_chunk:test")
         + tag(8, "metadata", modified_utf8_string("Structure 😀"))
         + integer("posX", -3) + integer("sizeY", 9) + text("mode", "LOAD")
         + text("rotation", "COUNTERCLOCKWISE_90") + text("mirror", "FRONT_BACK")
         + tag(5, "integrity", struct.pack(">f", 0.63)) + tag(4, "seed", struct.pack(">q", -123456789))
         + tag(1, "ignoreEntities", b"\0") + tag(1, "showboundingbox", b"\0")),
    ]
    if version >= 3337:
        second += [("sculk_catalyst", "sculk_catalyst", b""), ("sculk_shrieker", "sculk_shrieker", b"")]
    if version >= 3463:
        sherds = ("brick", "angler_pottery_sherd", "arms_up_pottery_sherd", "brick")
        if version >= 5023:
            decorations = compound("sherds", *(compound(side, text("id", "minecraft:" + sherd))
                                               for side, sherd in zip(("back", "left", "right", "front"), sherds)))
        else:
            decorations = sequence("sherds", 8, *(nbt_string("minecraft:" + sherd) for sherd in sherds))
        pot = decorations + compound("item", item(version, "apple", 2)[:-1])
        bookshelf = sequence("Items", 10, example_book(version, True, 5), item(version, "book", 1, 0))
        second += [
            ("calibrated_sculk_sensor", "calibrated_sculk_sensor", b""),
            ("chiseled_bookshelf", "chiseled_bookshelf", bookshelf),
            ("decorated_pot", "decorated_pot", pot),
            ("suspicious_sand", "brushable_block",
             tag(1, "hit_direction", b"\x04") + compound("item", item(version, "brick", 1)[:-1])),
            ("suspicious_gravel", "brushable_block", text("LootTable", "minecraft:archaeology/trail_ruins_common")),
        ]
    sections, tiles = [], []
    for height, entries in ((-2, first), (-3, second)):
        if not entries:
            continue
        states = [text(name_key, "minecraft:air") + b"\0"]
        packed = 0
        for x, (block, entity, extra) in enumerate(entries):
            states.append(text(name_key, "minecraft:" + block) + b"\0")
            packed |= (x + 1) << (x * 4)
            tiles.append(text("id", "minecraft:" + entity) + integer("x", x) + integer("y", height * 16)
                         + integer("z", 0) + extra + b"\0")
        palette = sequence("palette", 10, *states) + tag(12, "data", struct.pack(">IQ", 256, packed) + bytes(8 * 255))
        sections.append(tag(1, "Y", struct.pack("b", height)) + compound("block_states", palette) + biome + b"\0")
    return sections, tiles


def compound(name, *tags):
    return tag(10, name, b"".join(tags) + b"\0")


def sequence(name, kind, *entries):
    return tag(9, name, struct.pack(">BI", kind, len(entries)) + b"".join(entries))


def write_region(path, *chunks):
    path.parent.mkdir(parents=True, exist_ok=True)
    header = bytearray(8192)
    data = bytearray()
    for slot, raw in chunks:
        compressed = zlib.compress(raw)
        chunk_data = struct.pack(">IB", len(compressed) + 1, 2) + compressed
        sectors = (len(chunk_data) + 4095) // 4096
        sector = 2 + len(data) // 4096
        struct.pack_into(">I", header, slot * 4, (sector << 8) | sectors)
        data.extend(chunk_data.ljust(sectors * 4096, b"\0"))
    path.write_bytes(header + data)


def portal_poi(version, points, valid=True):
    records = [
        text("type", "minecraft:nether_portal") + tag(11, "pos", struct.pack(">Iiii", 3, *point)) + b"\0"
        for point in points
    ]
    return compound("", integer("DataVersion", version),
                    compound("Sections", compound("4", tag(1, "Valid", bytes([valid])),
                                                  sequence("Records", 10, *records))))


def item(version, name, count, slot=None, damage=None, repair=None, enchantments=None, potion=None, trim=None):
    components = version >= 3837
    fields = text("id", "minecraft:" + name)
    fields += integer("count", count) if components else tag(1, "Count", bytes([count]))
    data = []
    if damage is not None:
        data.append(integer("minecraft:damage" if components else "Damage", damage))
    if repair is not None:
        data.append(integer("minecraft:repair_cost" if components else "RepairCost", repair))
    if enchantments is not None:
        stored = name == "enchanted_book"
        if components:
            key = "minecraft:stored_enchantments" if stored else "minecraft:enchantments"
            levels = [integer(key, level) for key, level in enchantments]
            if version < 4325:
                levels = [compound("levels", *levels)]
            data.append(compound(key, *levels))
        else:
            key = "StoredEnchantments" if stored else "Enchantments"
            entries = [text("id", id) + tag(2, "lvl", struct.pack(">h", level)) + b"\0"
                       for id, level in enchantments]
            data.append(sequence(key, 10, *entries))
    if potion is not None:
        data.append(compound("minecraft:potion_contents", text("potion", potion))
                    if components else text("Potion", potion))
    if trim is not None:
        pattern, material = trim
        data.append(compound("minecraft:trim" if components else "Trim",
                             text("pattern", pattern), text("material", material)))
    if data:
        fields += compound("components" if components else "tag", *data)
    if slot is not None:
        fields += tag(1, "Slot", bytes([slot]))
    return fields + b"\0"


def filled_map(version, identifier, slot):
    property_name = "minecraft:map_id" if version >= 3837 else "map"
    property_group = "components" if version >= 3837 else "tag"
    return item(version, "filled_map", 1, slot)[:-1] + compound(property_group, integer(property_name, identifier)) + b"\0"


def explorer_maps(version):
    if version < 3837:
        def marker(name, kind):
            return text("id", name) + tag(1, "type", bytes([kind])) + b"\0"
        decorations = sequence("Decorations", 10, marker("unrelated", 8), marker("+", 9))
        unknown = sequence("Decorations", 10, marker("+", 99), marker("+", 9))
        return [
            item(version, "filled_map", 1, 19)[:-1] + compound("tag", integer("map", 19), decorations) + b"\0",
            item(version, "filled_map", 1, 20)[:-1] + compound("tag", integer("map", 900), unknown) + b"\0",
        ]

    # Starting with 26.3, the item ID wins even when the map has a different marker.
    named = version >= 5023
    return [
        item(version, "ocean_monument_map" if named else "filled_map", 1, 19)[:-1]
        + compound("components", integer("minecraft:map_id", 19),
                   compound("minecraft:map_decorations", compound("+", text("type", "red_x" if named else "monument"))))
        + b"\0",
        item(version, "filled_map", 1, 20)[:-1]
        + compound("components", integer("minecraft:map_id", 900),
                   compound("minecraft:map_decorations", compound("+", text("type", "monument" if named else "unknown"))))
        + b"\0",
    ]


def decorated_items(version):
    shield = item(version, "shield", 1, 14)[:-1]
    banner = item(version, "blue_banner", 2, 15)[:-1]
    blank = item(version, "white_banner", 1, 16)[:-1]
    filtered = item(version, "red_banner", 1, 17)[:-1]
    if version < 3837:
        old_pattern = integer("Color", 9) + text("Pattern", "flo") + b"\0"
        unknown = integer("Color", 1) + text("Pattern", "custom") + b"\0"
        return [
            shield + compound("tag", integer("Damage", 17), integer("RepairCost", 2),
                              compound("BlockEntityTag", integer("Base", 14), sequence("Patterns", 10, old_pattern))) + b"\0",
            banner + compound("tag", compound("BlockEntityTag", sequence("Patterns", 10, old_pattern)),
                              integer("HideFlags", 32)) + b"\0",
            blank + compound("tag", compound("BlockEntityTag")) + b"\0",
            filtered + compound("tag", compound("BlockEntityTag", sequence("Patterns", 10, unknown))) + b"\0",
        ]
    flower = text("color", "cyan") + text("pattern", "minecraft:flower") + b"\0"
    flow = text("color", "yellow") + text("pattern", "minecraft:flow") + b"\0"
    unknown = text("color", "brown") + text("pattern", "custom:unknown") + b"\0"
    return [
        shield + compound("components", integer("minecraft:damage", 17), integer("minecraft:repair_cost", 2),
                          text("minecraft:base_color", "red"),
                          compound("minecraft:block_entity_data", text("id", "minecraft:banner"), integer("Base", 3),
                                   sequence("patterns", 10, flower)),
                          sequence("minecraft:banner_patterns", 10, flow)) + b"\0",
        banner + compound("components", sequence("minecraft:banner_patterns", 10, flower)) + b"\0",
        blank + compound("components", compound("minecraft:block_entity_data", text("id", "minecraft:banner"),
                                                integer("Base", 3))) + b"\0",
        filtered + compound("components", sequence("minecraft:banner_patterns", 10, unknown)) + b"\0",
    ]


def named_armor(version):
    armor = item(version, "leather_chestplate", 1, 18)[:-1]
    name = '{"text":"Cuir 😺","color":"gold"}'
    lore = '{"text":"Souvenir","italic":true}'
    enchantment = "minecraft:protection"
    if version < 3837:
        ench = text("id", enchantment) + tag(2, "lvl", struct.pack(">h", 2)) + b"\0"
        display = compound("display", tag(8, "Name", modified_utf8_string(name)), integer("color", 0x112233),
                           sequence("Lore", 8, modified_utf8_string(lore), modified_utf8_string('"Two"')))
        return armor + compound("tag", integer("Damage", 12), integer("RepairCost", 7),
                                sequence("Enchantments", 10, ench), display) + b"\0"

    level = integer(enchantment, 2)
    if version < 4325:
        level = compound("levels", level)
        name_tag = tag(8, "minecraft:custom_name", modified_utf8_string(name))
        lore_tag = sequence("minecraft:lore", 8, modified_utf8_string(lore), modified_utf8_string('"Two"'))
        dye_tag = compound("minecraft:dyed_color", integer("rgb", 0x112233))
    else:
        name_tag = compound("minecraft:custom_name", tag(8, "text", modified_utf8_string("Cuir 😺")),
                            text("color", "gold"))
        lore_tag = sequence("minecraft:lore", 10,
                            text("text", "Souvenir") + tag(1, "italic", b"\1") + b"\0",
                            text("", '"Two"') + b"\0")
        dye_tag = integer("minecraft:dyed_color", 0x112233)
    return armor + compound("components", integer("minecraft:damage", 12), integer("minecraft:repair_cost", 7),
                            compound("minecraft:enchantments", level), name_tag, lore_tag, dye_tag) + b"\0"


def write_maps(world, version):
    namespaced = version >= 4786
    directory = world / ("data/minecraft/maps" if namespaced else "data")
    directory.mkdir(parents=True, exist_ok=True)
    colors = bytes(range(256)) * 64
    for identifier, dimensions, compressed in (
        (19, (text("dimension", "minecraft:the_nether"),), True),
        (3, (tag(1, "dimension", b"\xff"),), False),
        (42, (integer("dimension", 1),), True),
    ):
        fields = [*dimensions, integer("xCenter", -768), integer("zCenter", 192), tag(1, "scale", b"\x02"),
                  tag(1, "unlimitedTracking", b"\xff"), tag(1, "locked", b"\x01")]
        if identifier == 19:
            fields.append(tag(7, "colors", struct.pack(">I", len(colors)) + colors))
        if identifier == 42:
            fields.extend((tag(2, "width", struct.pack(">h", 64)), tag(2, "height", struct.pack(">h", 32))))
        data = compound("", integer("DataVersion", version), compound("data", *fields))
        filename = f"{identifier}.dat" if namespaced else f"map_{identifier}.dat"
        (directory / filename).write_bytes(gzip.compress(data) if compressed else data)



def item_frame(version, name, x, y, z, direction, displayed=None, rotation=0):
    location = (tag(11, "block_pos", struct.pack(">iiii", 3, x, y, z)) if version >= 4325
                else integer("TileX", x) + integer("TileY", y) + integer("TileZ", z))
    position = sequence("Pos", 6, *(struct.pack(">d", value + 0.5) for value in (x, y, z)))
    frame = text("id", "minecraft:" + name) + location + position
    frame += tag(1, "Facing", bytes([direction])) + tag(1, "ItemRotation", bytes([rotation]))
    if displayed is not None:
        frame += tag(10, "Item", displayed)
    return frame + b"\0"



def create_world(world, player=True, painting_x=8, version=3337, empty_section=False):
    namespaced = version >= 4786
    overworld, nether, end = ("dimensions/minecraft/overworld", "dimensions/minecraft/the_nether",
                             "dimensions/minecraft/the_end") if namespaced else ("", "DIM-1", "DIM1")
    world.mkdir(parents=True)
    sidecars = world / "data/minecraft"
    if namespaced:
        sidecars.mkdir(parents=True)

    def write_sidecar(path, *fields):
        path.parent.mkdir(parents=True, exist_ok=True)
        data = compound("", integer("DataVersion", version), compound("data", *fields))
        path.write_bytes(gzip.compress(data))

    metadata = [integer("DataVersion", version), compound("Version", integer("Id", version)),
                text("LevelName", "Native test"), integer("GameType", 3)]
    if version >= 4554:
        metadata.append(compound("spawn", tag(11, "pos", struct.pack(">iiii", 3, 114, -1, -227))))
    else:
        metadata.append(integer("SpawnY", -1))

    generation = (tag(4, "seed", struct.pack(">q", -1234567812345)), tag(1, "bonus_chest", b"\1"))
    game_rules = (tag(1, "minecraft:keep_inventory", b"\1"), integer("minecraft:random_tick_speed", 8),
                  integer("minecraft:fire_spread_radius_around_player", 0), integer("minecraft:respawn_radius", 15))
    if namespaced:
        write_sidecar(sidecars / "world_gen_settings.dat", *generation)
        write_sidecar(sidecars / "game_rules.dat", *game_rules)
        write_sidecar(sidecars / "weather.dat", integer("rain_time", 2399), tag(1, "raining", b"\1"))
        metadata.append(compound("difficulty_settings", text("difficulty", "hard"), tag(1, "hardcore", b"\1")))
    else:
        metadata.append(compound("WorldGenSettings", *generation))
        if version >= 4671:
            metadata.append(compound("game_rules", *game_rules))
        else:
            metadata.append(compound("GameRules", text("keepInventory", "true"), text("randomTickSpeed", "8")))
    if version in (3698, 3700):
        metadata.append(compound("DataPacks", sequence("Enabled", 8, nbt_string("update_1_21"))))
    if player:
        positions = [struct.pack(">d", value) for value in (8.5, 65.0, -0.5)]
        rotation = [struct.pack(">f", value) for value in (42.5, -10.0)]
        apple = item(version, "apple", 5, 7)
        map_item = filled_map(version, 19, 8)
        player_fields = [sequence("Pos", 6, *positions), sequence("Rotation", 5, *rotation),
                         text("Dimension", "minecraft:overworld"), integer("playerGameType", 3)]
        enchantments = [("minecraft:mending", 1), ("protection", 3), ("minecraft:feather_falling", 4)]
        boots = item(version, "iron_boots", 1, None if version >= 4325 else 100,
                     damage=40, repair=7, enchantments=enchantments,
                     trim=("minecraft:coast", "minecraft:amethyst") if version >= 3337 else None)
        if version >= 4325:
            player_fields.extend((sequence("Inventory", 10, apple, map_item),
                                  compound("equipment", tag(10, "feet", boots),
                                           tag(10, "offhand", item(version, "shield", 1)))))
        else:
            player_fields.append(sequence("Inventory", 10, apple, map_item,
                                          item(version, "shield", 1, 150), boots))
        if namespaced:
            metadata.append(tag(11, "singleplayer_uuid", struct.pack(">IIIII", 4, 0x2EC5AD91, 0xDBA94CDD,
                                                                    0xA72772C2, 0xE362D91C)))
            name = "2ec5ad91-dba9-4cdd-a727-72c2e362d91c.dat"
            write_sidecar(world / "players" / "data" / name, *player_fields)
        else:
            metadata.append(compound("Player", *player_fields))
    (world / "level.dat").write_bytes(gzip.compress(compound("", compound("Data", *metadata))))
    if player:
        write_maps(world, version)

    name_key = "id" if version >= 5023 else "Name"
    properties_key = "properties" if version >= 5023 else "Properties"
    for folder, biome_name in ((overworld, "plains"), (nether, "nether_wastes"), (end, "the_end")):
        main = folder == overworld
        target = world / folder / "region"
        target.mkdir(parents=True, exist_ok=True)
        biome = sequence("palette", 8, nbt_string("minecraft:" + biome_name))
        y = tag(1, "Y", b"\x04")
        ground = {"plains": "grass_block", "nether_wastes": "netherrack", "the_end": "end_stone"}[biome_name]
        states = sequence("palette", 10, text(name_key, "minecraft:" + ground) + b"\0")
        if player and folder == nether:
            portal = text(name_key, "minecraft:nether_portal") + compound(properties_key, text("axis", "x")) + b"\0"
            states = sequence("palette", 10, text(name_key, "minecraft:" + ground) + b"\0", portal)
            words = [0] * 256
            for block_y in (0, 1, 2):
                words[block_y * 16] = 0x1100
            states += tag(12, "data", struct.pack(">I256Q", len(words), *words))
            poi = portal_poi(version, [(x, y, 0) for y in range(64, 67) for x in (2, 3)])
            write_region(world / folder / "poi/r.0.0.mca", (0, poi))
        block_entities = []
        if main and player:
            def chest(kind):
                return text(name_key, "minecraft:chest") + compound(properties_key, text("facing", "north"),
                        text("type", kind), text("waterlogged", "false")) + b"\0"

            ground_state = text(name_key, "minecraft:grass_block") + compound(properties_key, text("snowy", "false")) + b"\0"
            machinery = [
                ("furnace", (("facing", "north"), ("lit", "true"))),
                ("blast_furnace", (("facing", "north"), ("lit", "true"))),
                ("smoker", (("facing", "north"), ("lit", "true"))),
                ("hopper", (("facing", "down"), ("enabled", "true"))),
                ("dispenser", (("facing", "north"), ("triggered", "false"))),
                ("dropper", (("facing", "north"), ("triggered", "false"))),
                ("trapped_chest", (("facing", "north"), ("type", "single"), ("waterlogged", "false"))),
            ]
            entries = [text(name_key, "minecraft:" + name)
                       + compound(properties_key, *(text(key, value) for key, value in props)) + b"\0"
                       for name, props in machinery]
            bell = text(name_key, "minecraft:bell") + compound(properties_key, text("attachment", "floor"),
                                                              text("facing", "north"), text("powered", "false")) + b"\0"
            states = sequence("palette", 10, ground_state, chest("left"), chest("right"), *entries, bell)
            states += tag(12, "data", struct.pack(">IQ", 256, 0xA00987654321) + bytes(8 * 255))
            block_entities.append(text("id", "minecraft:bell") + integer("x", 11) + integer("y", 64)
                                  + integer("z", 0) + b"\0")
            tile_item = item(version, "apple", 3, 5)
            book = item(version, "enchanted_book", 1, 9, enchantments=[
                ("minecraft:unbreaking", 3), ("minecraft:sharpness", 5), ("custom:unknown", 1)])
            bottles = [item(version, "potion", 1, 10, potion="minecraft:long_night_vision"),
                       item(version, "splash_potion", 1, 11, potion="minecraft:strong_healing"),
                       item(version, "lingering_potion", 1, 12, potion="custom:unknown"),
                       item(version, "tipped_arrow", 6, 13, potion="minecraft:long_poison")]
            for x in (0, 1):
                block_entities.append(text("id", "minecraft:chest") + integer("x", x) + integer("y", 64)
                                      + integer("z", 0) + sequence("Items", 10, tile_item, filled_map(version, 19, 6),
                                                                    filled_map(version, 900, 7), book, *bottles,
                                                                    *decorated_items(version), named_armor(version), *explorer_maps(version))
                                  + (text("LootTable", "minecraft:chests/buried_treasure") if x == 0
                                     else tag(8, "CustomName", modified_utf8_string('{"text":"Mes outils ⚒","bold":true}')))
                                  + b"\0")
            for x, (name, _) in enumerate(machinery, 2):
                fields = [text("id", "minecraft:" + name), integer("x", x),
                          integer("y", 64), integer("z", 0)]
                if name in {"furnace", "blast_furnace", "smoker"}:
                    timer_keys = ("BurnTime", "CookTime", "CookTimeTotal") if version < 4189 else (
                        "lit_time_remaining", "cooking_time_spent", "lit_total_time")
                    fields.extend(integer(key, time) for key, time in zip(timer_keys, (44, 12, 200)))
                else:
                    fields.append(sequence("Items", 10, item(version, "apple", 3, 1)))
                if name == "dispenser":
                    fields.append(text("LootTable", "minecraft:chests/jungle_temple_dispenser"))
                if name == "hopper":
                    fields.append(integer("TransferCooldown", 19))
                block_entities.append(b"".join(fields) + b"\0")
        biome_section = compound("biomes", biome)
        if version >= 5128 and main:
            climate = sequence("palette", 8, nbt_string("minecraft:forest"), nbt_string("minecraft:plains"))
            climate += tag(12, "data", struct.pack(">IQ", 1, 0x7802E1A3F0F31E30))
            biome_section = compound("noise_biomes", climate)
        section = y + compound("block_states", states) + biome_section + b"\0"
        sections = [section]
        if empty_section and main:
            empty = tag(1, "Y", b"\x0c")
            empty += compound("block_states", sequence("palette", 10, text(name_key, "minecraft:air") + b"\0"))
            sections.append(empty + compound("biomes", biome) + b"\0")
        if main and player:
            dragon_power = (("powered", "true"),) if version >= 3578 else ()
            skull_power = (("powered", "false"),) if version >= 3578 else ()
            hanging_sign = version >= 3463
            generated_states = [
                text(name_key, "minecraft:" + name)
                + compound(properties_key, *(text(key, value) for key, value in props)) + b"\0"
                for name, props in [
                    ("air", ()),
                    ("spruce_stairs", (("facing", "west"), ("half", "top"), ("shape", "straight"),
                                       ("waterlogged", "true"))),
                    ("note_block", (("instrument", "harp"), ("note", "9"), ("powered", "false"))),
                    ("potted_dandelion", ()),
                    ("red_bed", (("facing", "north"), ("part", "foot"), ("occupied", "false"))),
                    ("red_bed", (("facing", "north"), ("part", "head"), ("occupied", "false"))),
                    ("purple_shulker_box", (("facing", "east"),)),
                    ("blue_banner", (("rotation", "8"),)),
                    ("red_wall_banner", (("facing", "west"),)),
                    ("dragon_head", (("rotation", "11"), *dragon_power)),
                    ("skeleton_wall_skull", (("facing", "south"), *skull_power)),
                    ("end_gateway", ()),
                    ("ender_chest", (("facing", "west"), ("waterlogged", "false"))),
                    ("end_portal", ()),
                    ("oak_sign", (("rotation", "11"), ("waterlogged", "false"))),
                    *([("oak_wall_hanging_sign", (("facing", "east"), ("waterlogged", "false")))] if hanging_sign else []),
                ]
            ]
            for height, packed in ((5, 0x321), (-1, 0xFEDCBA98765324 if hanging_sign else 0xEDCBA98765324)):
                generated_palette = sequence("palette", 10, *generated_states)
                generated_palette += tag(12, "data", struct.pack(">IQ", 256, packed) + bytes(8 * 255))
                sections.append(tag(1, "Y", struct.pack("b", height)) + compound("block_states", generated_palette)
                                + biome_section + b"\0")
            block_entities.append(text("id", "minecraft:bed") + integer("x", 0) + integer("y", -16)
                                  + integer("z", 0) + b"\0")
            block_entities.append(text("id", "minecraft:shulker_box") + integer("x", 4) + integer("y", -16)
                                  + integer("z", 0) + sequence("Items", 10, item(version, "apple", 3, 26)) + b"\0")
            for x in (5, 6):
                fields = [text("id", "minecraft:banner"), integer("x", x), integer("y", -16), integer("z", 0)]
                if x == 5:
                    fields.append(text("CustomName", '{"text":"Ominous Banner"}'))
                    fields.append(sequence("Patterns", 10,
                                           integer("Color", 0) + text("Pattern", "drs") + b"\0",
                                           integer("Color", 13) + text("Pattern", "flo") + b"\0",
                                           integer("Color", 16) + text("Pattern", "cr") + b"\0"))
                else:
                    fields.append(sequence("patterns", 10,
                                           text("color", "lime") + text("pattern", "minecraft:diagonal_right") + b"\0",
                                           text("color", "yellow") + text("pattern", "minecraft:flow") + b"\0",
                                           text("color", "red") + text("pattern", "custom:unknown") + b"\0"))
                block_entities.append(b"".join(fields) + b"\0")
            for x, name, extra in (
                (7, "skull", b""),
                (8, "skull", b""),
                (9, "end_gateway", tag(4, "Age", struct.pack(">q", 0x100000005))
                 + tag(11, "exit_portal", struct.pack(">Iiii", 3, -1024, 94, 512))),
                (10, "ender_chest", b""),
                (11, "end_portal", b""),
            ):
                block_entities.append(text("id", "minecraft:" + name) + integer("x", x) + integer("y", -16)
                                      + integer("z", 0) + extra + b"\0")
            block_entities.append(text("id", "minecraft:sign") + integer("x", 12) + integer("y", -16)
                                  + integer("z", 0) + b"".join(sign_fields(version)) + b"\0")
            if hanging_sign:
                block_entities.append(text("id", "minecraft:hanging_sign") + integer("x", 13) + integer("y", -16)
                                      + integer("z", 0) + b"".join(sign_fields(version)) + b"\0")
            utility_sections, utility_entities = utility_blocks(version, name_key, biome_section)
            sections.extend(utility_sections)
            block_entities.extend(utility_entities)
        chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                         text("Status", "minecraft:full"), sequence("sections", 10, *sections),
                         sequence("block_entities", 10, *block_entities))
        if main and player:
            terrain_states = [
                ground_state,
                text(name_key, "minecraft:deepslate") + compound(properties_key, text("axis", "y")) + b"\0",
                text(name_key, "minecraft:deepslate_redstone_ore")
                + compound(properties_key, text("lit", "false")) + b"\0",
                text(name_key, "minecraft:oak_slab")
                + compound(properties_key, text("type", "bottom"), text("waterlogged", "true")) + b"\0",
                text(name_key, "minecraft:water") + compound(properties_key, text("level", "3")) + b"\0",
                text(name_key, "minecraft:lava") + compound(properties_key, text("level", "2")) + b"\0",
                text(name_key, "minecraft:oak_planks") + b"\0",
                text(name_key, "minecraft:clay" if version < 3105 else "minecraft:mud") + b"\0",
            ]
            ground_palette = sequence("palette", 10, *terrain_states)
            ground_palette += tag(12, "data", struct.pack(">IQ", 256, 0x76543210) + bytes(8 * 255))
            if version >= 5128:
                # A nonuniform per-block palette exercises coordinate ordering and packing.
                climate = sequence("palette", 8, *(nbt_string("minecraft:" + name)
                                                   for name in ("plains", "forest", "desert", "taiga")))
                words = [sum(((i + i // 32 + i // 256 + 1) % 3) << (j * 2)
                             for j, i in enumerate(range(start, start + 32)))
                         for start in range(0, 4096, 32)]
                climate += tag(12, "data", struct.pack(">I", len(words))
                               + b"".join(struct.pack(">Q", word) for word in words))
                mixed = y + compound("block_states", ground_palette) + compound("biomes", climate) + b"\0"
            else:
                mixed = y + compound("block_states", ground_palette) + compound("biomes", biome) + b"\0"
            adjacent_version = 3700 if version == 3837 else version
            adjacent = compound("", integer("DataVersion", adjacent_version), integer("xPos", 1), integer("zPos", 0),
                                text("Status", "minecraft:full"), sequence("sections", 10, mixed))
            write_region(target / "r.0.0.mca", (0, chunk), (1, adjacent))
        else:
            write_region(target / "r.0.0.mca", (0, chunk))

    if player:
        positions = [struct.pack(">d", value) for value in (painting_x + 0.5, 65.0, 0.5)]
        legacy = version < 3105
        tile = (integer("TileX", painting_x) + integer("TileY", 65) + integer("TileZ", 0)
                if version < 4325 else tag(11, "block_pos", struct.pack(">iiii", 3, painting_x, 65, 0)))
        painting = (text("id", "minecraft:painting") + text("Motive" if legacy else "variant", "minecraft:pool")
                    + tag(1, "Facing" if legacy else "facing", b"\0") + tile + sequence("Pos", 6, *positions) + b"\0")
        cow = text("id", "minecraft:cow") + sequence("Pos", 6, *positions) + b"\0"
        framed_map = item_frame(version, "item_frame", 9, 64, 0, 2, filled_map(version, 19, None), 3)
        frame_above = item_frame(version, "glow_item_frame", 10, 80, 0, 1)
        sword = item(version, "iron_sword", 1, damage=5, repair=2, enchantments=[("minecraft:sharpness", 4)])
        waterlogged = item_frame(version, "glow_item_frame", 19, 64, 0, 5, sword)
        entities = compound("", integer("DataVersion", version), tag(11, "Position", struct.pack(">iii", 2, 0, 0)),
                            sequence("Entities", 10, painting, cow, framed_map, frame_above))
        adjacent_entities = compound("", integer("DataVersion", version),
                                     tag(11, "Position", struct.pack(">iii", 2, 1, 0)),
                                     sequence("Entities", 10, waterlogged))
        frame_only = item_frame(version, "item_frame", 32, 63, 1, 0)
        orphan = compound("", integer("DataVersion", version), tag(11, "Position", struct.pack(">iii", 2, 2, 0)),
                          sequence("Entities", 10, frame_only))
        distant = compound("", integer("DataVersion", version), tag(11, "Position", struct.pack(">iii", 2, -32, 0)),
                           sequence("Entities", 10, item_frame(version, "glow_item_frame", -512, -1, 1, 4)))
        write_region(world / overworld / "entities/r.0.0.mca", (0, entities), (1, adjacent_entities), (2, orphan))
        write_region(world / overworld / "entities/r.-1.0.mca", (0, distant))


def create_numeric_world(world, version):
    world.mkdir(parents=True)
    metadata = [integer("version", 19133), text("generatorName", "default"), text("LevelName", "Legacy numeric")]
    if version:
        metadata.extend((integer("DataVersion", version), compound("Version", integer("Id", version))))
    (world / "level.dat").write_bytes(gzip.compress(compound("", compound("Data", *metadata))))

    blocks = bytearray([1] * 4096)
    blocks[1] = 54
    data = bytearray(2048)
    data[0] = 0x20
    section = (tag(1, "Y", b"\0") + tag(7, "Blocks", struct.pack(">I", 4096) + blocks) +
               tag(7, "Data", struct.pack(">I", 2048) + data) + b"\0")
    apple = tag(2, "id", struct.pack(">h", 260)) + tag(1, "Count", b"\x03") + tag(1, "Slot", b"\x01") + b"\0"
    chest = (text("id", "Chest" if version < 819 else "minecraft:chest") + integer("x", 1) + integer("y", 0) +
             integer("z", 0) + sequence("Items", 10, apple) + b"\0")

    def hanging_entity(old, modern, x, y, z, direction):
        return (text("id", old if version < 819 else "minecraft:" + modern) +
                integer("TileX", x) + integer("TileY", y) + integer("TileZ", z) +
                sequence("Pos", 6, *(struct.pack(">d", value + 0.5) for value in (x, y, z))) +
                tag(1, "Facing", bytes([direction])))

    painting = hanging_entity("Painting", "painting", 2, 1, 1, 2) + text("Motive", "Kebab") + b"\0"
    frame = hanging_entity("ItemFrame", "item_frame", 5, 1, 5, 1) + tag(10, "Item", apple) + b"\0"
    biomes = bytes([1, 1, 2, 2, 3, 3, 4, 4] * 32)
    column = compound("", integer("DataVersion", version), compound(
        "Level", integer("xPos", 0), integer("zPos", 0), tag(1, "TerrainPopulated", b"\1"),
        sequence("Sections", 10, section), tag(7, "Biomes", struct.pack(">I", len(biomes)) + biomes),
        sequence("TileEntities", 10, chest), sequence("Entities", 10, painting, frame)
    ))
    write_region(world / "region/r.0.0.mca", (0, column))



def numeric_potion_stack(slot, damage=None, named=False, properties=b""):
    identifier = text("id", "minecraft:potion") if named else tag(2, "id", struct.pack(">h", 373))
    item_tags = identifier + tag(1, "Slot", bytes([slot])) + tag(1, "Count", bytes([slot % 3 + 1]))
    if damage is not None:
        item_tags += tag(2, "Damage", struct.pack(">H", damage))
    return item_tags + properties + b"\0"


def create_numeric_potion_world(world, damage_values):
    world.mkdir(parents=True)
    custom_name = compound("tag", compound("display", text("Name", "Old splash potion")),
                           text("Potion", "fast_chunk:ignored_nbt_potion"), integer("RepairCost", 7))
    inventory = sequence("Inventory", 10, numeric_potion_stack(0),
                         numeric_potion_stack(1, 0xC405, named=True, properties=custom_name),
                         numeric_potion_stack(2, 0x7FFF), numeric_potion_stack(3, 0x2021))
    metadata = compound("Data", integer("version", 19133), text("generatorName", "default"),
                        text("LevelName", "Legacy potion metadata"), compound("Player", inventory))
    (world / "level.dat").write_bytes(gzip.compress(compound("", metadata)))

    blocks = b"\x36" + bytes(4095)
    section = (tag(1, "Y", b"\0") + tag(7, "Blocks", struct.pack(">I", 4096) + blocks) +
               tag(7, "Data", struct.pack(">I", 2048) + b"\x02" + bytes(2047)) + b"\0")
    biomes = tag(7, "Biomes", struct.pack(">I", 256) + bytes([1] * 256))
    for region_x, region_start in enumerate(range(0, len(damage_values), 27 * 1024)):
        columns = []
        region_values = damage_values[region_start:region_start + 27 * 1024]
        for position, start in enumerate(range(0, len(region_values), 27)):
            x, z = region_x * 32 + position % 32, position // 32
            items = [numeric_potion_stack(slot, damage, named=slot % 2 == 1)
                     for slot, damage in enumerate(region_values[start:start + 27])]
            chest = (text("id", "Chest") + integer("x", x * 16) + integer("y", 0) +
                     integer("z", z * 16) + sequence("Items", 10, *items) + b"\0")
            column = compound("", compound(
                "Level", integer("xPos", x), integer("zPos", z), tag(1, "TerrainPopulated", b"\1"),
                sequence("Sections", 10, section), biomes, sequence("TileEntities", 10, chest)
            ))
            columns.append((position, column))
        write_region(world / f"region/r.{region_x}.0.mca", *columns)


def create_flattened_world(world, version, cave_experiment=False):
    """Write a pre-1.18 Anvil column with the source version's palette and biome layout."""
    world.mkdir(parents=True)
    fields = [integer("DataVersion", version), compound("Version", integer("Id", version)),
              text("LevelName", "Flattened Anvil test")]
    seed = struct.pack(">q", -9125267)
    if version >= 2566:
        fields.append(compound("WorldGenSettings", tag(4, "seed", seed)))
    else:
        fields.extend((tag(4, "RandomSeed", seed), text("generatorName", "default")))
    if version >= 2724:
        fields.append(compound("Player", sequence("Inventory", 10, item(version, "grass_path", 1, 0))))
    (world / "level.dat").write_bytes(gzip.compress(compound("", compound("Data", *fields))))

    names = ("stone", "deepslate" if version >= 2724 else "andesite", "diorite", "granite", "air",
             "iron_ore", "coal_ore", "sandstone", "clay", "gravel", "sand", "obsidian",
             "bedrock", "dirt", "oak_planks", "glass", "oak_log")
    palette = [text("Name", "minecraft:" + name) + b"\0" for name in names]
    if version >= 2724:
        palette.extend((text("Name", "minecraft:grass_path") + b"\0",
                        text("Name", "minecraft:cauldron") + compound("Properties", text("level", "3")) + b"\0",
                        text("Name", "minecraft:activator_rail") +
                        compound("Properties", text("powered", "false"), text("shape", "north_south")) + b"\0"))
    states = sequence("Palette", 10, *palette)
    entries = [(i + i // 32 + i // 256) % len(palette) for i in range(4096)]
    if version < 2566:
        packed = sum(entry << (i * 5) for i, entry in enumerate(entries))
        words = [(packed >> i) & ((1 << 64) - 1) for i in range(0, len(entries) * 5, 64)]
    else:
        words = [sum(entry << (i * 5) for i, entry in enumerate(entries[start:start + 12]))
                 for start in range(0, len(entries), 12)]
    states += tag(12, "BlockStates", struct.pack(f">I{len(words)}Q", len(words), *words))
    sky_light = tag(7, "SkyLight", struct.pack(">I", 2048) + bytes([0xFF]) * 2048)
    layers = [tag(1, "Y", b"\x00") + states + sky_light + b"\0"]
    if cave_experiment:
        layers.insert(0, tag(1, "Y", b"\xfc") + states + sky_light + b"\0")
        packs = world / "datapacks"
        packs.mkdir()
        with ZipFile(packs / "caves-and-cliffs.zip", "w") as archive:
            archive.writestr("data/minecraft/dimension_type/overworld.json",
                             '{"min_y": -64, "height": 384, "example": "🧱"}')
    sections = sequence("Sections", 10, *layers)
    count = 1024 if version >= 2225 else 256
    biome_ids = [1 + (i // 7 + i // 256) % 4 for i in range(count)]
    biomes = tag(11, "Biomes", struct.pack(f">I{count}i", count, *biome_ids))
    status = "decorated" if version < 1952 else "full"
    column = compound("", integer("DataVersion", version),
                      compound("Level", integer("xPos", 0), integer("zPos", 0), text("Status", status), sections, biomes))
    write_region(world / "region/r.0.0.mca", (0, column))
    write_maps(world, version)


def read_records(path):
    result = {}
    with path.open("rb") as stream:
        while header := stream.read(5):
            length, key_length = struct.unpack("<IB", header)
            key, payload = stream.read(key_length), stream.read(length)
            assert len(key) == key_length and len(payload) == length and key not in result
            result[key] = payload
    return result


def varint(data, position):
    value = 0
    for shift in range(0, 64, 7):
        byte = data[position]
        position += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, position
    raise AssertionError("Invalid LevelDB varint")


def uses_raw_zlib(database):
    for path in database.glob("*.ldb"):
        table = path.read_bytes()
        footer = table[-48:]
        _, cursor = varint(footer, 0)  # Metaindex offset
        _, cursor = varint(footer, cursor)  # Metaindex length
        index_offset, cursor = varint(footer, cursor)
        index_length, _ = varint(footer, cursor)
        index_end = index_offset + index_length
        index = table[index_offset:index_end]
        encoding = table[index_end]
        if encoding == 4:
            index = zlib.decompress(index, -15)
        else:
            assert encoding == 0
        restarts, = struct.unpack_from("<I", index, len(index) - 4)
        limit = len(index) - 4 * (restarts + 1)
        cursor = 0
        while cursor < limit:
            _, cursor = varint(index, cursor)
            key_length, cursor = varint(index, cursor)
            handle_length, cursor = varint(index, cursor)
            handle_start = cursor + key_length
            offset, position = varint(index, handle_start)
            length, _ = varint(index, position)
            if table[offset + length] == 4:
                return True
            cursor = handle_start + handle_length
    return False


def timed(command, **kwargs):
    started = time.monotonic()
    subprocess.run(command, check=True, **kwargs)
    return time.monotonic() - started


def mapping_reports(source, version):
    reports = ROOT / "cli/data/java"
    # The numeric source uses the later named-state report for its transformed blocks.
    blocks = reports / ("1.16.5" if version < 1519 else source) / "blocks.json"
    items = "-" if version < 1519 else reports / source / "items.json"
    return blocks, items


def make_tables(reference, work, source, version, target):
    terrain, rules = work / "terrain.fcb", work / "level.nbt"
    blocks, items = mapping_reports(source, version)
    versions = str(version), str(target)
    subprocess.run([*reference, "TerrainReference", "mappings", blocks, terrain, *versions, work / "block-states.nbt.zlib"], check=True)
    subprocess.run([*reference, "WorldReference", "rules", rules, items, *versions], check=True)
    return terrain, rules


def make_packaged_profiles(reference, destination, source, version, targets):
    blocks, items = mapping_reports(source, version)
    entries = [{"directory": str(destination / f"java-{source}-bedrock-{target}"), "protocol": protocol}
               for target, protocol in targets]
    with TemporaryDirectory() as temporary:
        plan = Path(temporary) / "profiles.json"
        plan.write_text(json.dumps(entries), encoding="utf-8")
        subprocess.run([*reference, "WorldReference", "profiles", plan, blocks, items, str(version)], check=True)


def pack_profiles(args, profiles):
    """Join generated tables into the single file used by the packaged programs."""
    output = profiles.with_name("conversion-tables.bin")
    subprocess.run([args.native, "pack-profiles", profiles, output, "fast"], check=True, stdout=subprocess.DEVNULL)
    return output


def compress_profile_file(path, magic):
    raw = path.read_bytes()
    if raw.startswith(magic):
        return
    packed = magic + struct.pack(">I", len(raw)) + zlib.compress(raw)
    if len(packed) >= len(raw):
        return
    temporary = path.with_suffix(path.suffix + ".tmp")
    try:
        temporary.write_bytes(packed)
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)


def compress_terrain_mappings(terrain):
    compress_profile_file(terrain, b"FCBZ")


def compress_level_rules(rules):
    compress_profile_file(rules, b"FCNZ")


def normalize_item_block_entity_warning(value):
    # Chunker uses Object.toString() here. Its hash depends on the JVM's enum identities.
    return re.sub(r"((?:DecoratedPot|Shelf|ChiseledBookshelf|Campfire|Crafter)BlockEntity@)(?:[0-9a-f]+|\[[^\]]*\])",
                  r"\1<contents>", value)


def run_world_conversion(args, reference, work, world, terrain, rules, target, desktop_source=None,
                         desktop_options=None, normalize_warning=None):
    expected, actual = work / "expected", work / "native"
    release = "BEDROCK_1_" + target.replace(".", "_")
    stock_command = [args.java, "-Xmx384M", "-jar", args.reference_jar, "-i", world, "-f", release, "-o", expected]
    if desktop_source is None:
        reference_time = timed(stock_command)
        native_time = timed([args.native, "java-bedrock-world", world, terrain, rules, actual])
    else:
        profiles = work / "profiles"
        name = f"1.{target}" if "." in target else f"1.{target}.0"
        profile = profiles / f"java-{desktop_source}-bedrock-{name}"
        profile.mkdir(parents=True)
        copyfile(terrain, profile / "terrain.fcb")
        block_states = terrain.with_name("block-states.nbt.zlib")
        if block_states.exists():
            copyfile(block_states, profile / block_states.name)
        copyfile(rules, profile / "level.nbt")
        if block_states.exists():
            profiles = pack_profiles(args, profiles)
        started = time.monotonic()
        stock = subprocess.run(stock_command, capture_output=True, text=True, encoding="utf-8", check=True)
        reference_time = time.monotonic() - started
        started = time.monotonic()
        options = {"enableCompact": True, **(desktop_options or {})}
        result = subprocess.run([args.native, "java-bedrock-profile", profiles, world, release, actual,
                                 json.dumps(options)], capture_output=True)
        assert result.returncode == 0, result.stderr.decode("utf-8", errors="replace")
        native_time = time.monotonic() - started
        report = json.loads(result.stdout.splitlines()[-1])
        native_warnings = {(entry["type"].lower(), entry["value"]) for entry in report["missingIdentifiers"]}
        stock_warnings = {(category.replace(" ", "_"), value) for category, value in
                          re.findall(r"^Missing ([\w ]+?) mapping for (.+)$", stock.stdout + stock.stderr, re.MULTILINE)}
        if normalize_warning:
            stock_warnings = {(category, normalize_warning(value)) for category, value in stock_warnings}
            native_warnings = {(category, normalize_warning(value)) for category, value in native_warnings}
        assert stock_warnings == native_warnings, (desktop_source, stock_warnings - native_warnings,
                                                   native_warnings - stock_warnings)

    subprocess.run([*reference, "WorldReference", "world-records", expected, actual], check=True)
    a, b = read_records(expected / "records.bin"), read_records(actual / "records.bin")
    return a, b, reference_time, native_time


def compare_desktop_dispatch(args, reference, work):
    world = work / "source"
    create_world(world, player=False)
    sword = item(3337, "iron_sword", 1, 0, enchantments=[("minecraft:sweeping", 3)])
    level = compound("", compound("Data", integer("DataVersion", 3337), compound("Version", integer("Id", 3337)),
                                text("LevelName", "Desktop conversion"), compound("WorldGenSettings"),
                                compound("Player", sequence("Inventory", 10, sword))))
    (world / "level.dat").write_bytes(gzip.compress(level))
    profiles = work / "profiles"
    profile = profiles / "java-1.19.4-bedrock-1.20.80"
    profile.mkdir(parents=True)
    _, rules = make_tables(reference, profile, "1.19.4", 3337, 671)
    cow = text("id", "minecraft:cow") + b"\0"
    entities = compound("", integer("DataVersion", 3337), tag(11, "Position", struct.pack(">iii", 2, 0, 0)),
                        sequence("Entities", 10, cow, cow))
    write_region(world / "entities/r.0.0.mca", (0, entities))
    expected, actual = work / "expected", work / "native"
    release = "BEDROCK_R20_80"
    stock = subprocess.run([args.java, "-Xmx384M", "-jar", args.reference_jar,
                            "-i", world, "-f", release, "-o", expected], capture_output=True, check=True)
    diagnostics = stock.stdout + stock.stderr
    assert b"Missing entity mapping for COW" in diagnostics
    assert b"Missing enchantment mapping for SWEEPING_EDGE" in diagnostics
    # The desktop request gives the options directly, so an imported settings file has no precedence.
    (world / "converter_settings.chunker.json").write_text('{"ignored":', encoding="utf-8")
    converted = subprocess.run([args.native, "java-bedrock-profile", profiles, world, release, actual,
                                '{"enableCompact": true}'], capture_output=True, check=True)
    progress, report = converted.stdout.splitlines()
    assert progress == b"Compacting output"
    assert json.loads(report) == {"missingIdentifiers": [
        {"type": "ENCHANTMENT", "identifier": "enchantment: SWEEPING_EDGE", "value": "SWEEPING_EDGE"},
        {"type": "ENTITY", "identifier": "entity: COW", "value": "COW"}
    ]}
    subprocess.run([*reference, "WorldReference", "compare-level", expected / "level.dat", actual / "level.dat"], check=True)
    for result in expected, actual:
        subprocess.run([*reference, "WorldReference", "dump", result / "db", result / "records.bin"], check=True)
    assert_matching_records(read_records(expected / "records.bin"), read_records(actual / "records.bin"), work.name)

    compress_level_rules(rules)
    packed = rules.read_bytes()
    assert packed.startswith(b"FCNZ")
    compressed_output = work / "compressed-rules"
    result = subprocess.run([args.native, "java-bedrock-profile", profiles, world, release, compressed_output,
                             '{"enableCompact": true}'], capture_output=True, check=True)
    assert result.stdout == converted.stdout
    subprocess.run([*reference, "WorldReference", "compare-level", actual / "level.dat",
                    compressed_output / "level.dat"], check=True)
    subprocess.run([*reference, "WorldReference", "dump", compressed_output / "db",
                    compressed_output / "records.bin"], check=True)
    assert_matching_records(read_records(actual / "records.bin"), read_records(compressed_output / "records.bin"),
                            "compressed level rules")
    invalid_output = work / "invalid-compressed-rules"
    for invalid in (packed[:-1], packed[:4] + struct.pack(">I", 64 * 1024 * 1024 + 1) + packed[8:]):
        rules.write_bytes(invalid)
        result = subprocess.run([args.native, "java-bedrock-profile", profiles, world, release, invalid_output,
                                 "{}"], capture_output=True)
        assert result.returncode == 1 and b"level rules" in result.stderr and not invalid_output.exists()
    rules.write_bytes(packed)

    unsupported = work / "unsupported"
    result = subprocess.run([args.native, "java-bedrock-profile", profiles, world, "BEDROCK_R26_70", unsupported,
                             "{}"], check=False)
    assert result.returncode == 2 and not unsupported.exists()
    unknown = text("id", "unknown:custom_entity") + b"\0"
    entities = compound("", integer("DataVersion", 3337), tag(11, "Position", struct.pack(">iii", 2, 0, 0)),
                        sequence("Entities", 10, unknown))
    write_region(world / "entities/r.0.0.mca", (0, entities))
    result = subprocess.run([args.native, "java-bedrock-profile", profiles, world, release, unsupported, "{}"],
                            capture_output=True, check=False)
    assert result.returncode == 1 and not unsupported.exists()
    print("Desktop profile matched Chunker records and entity diagnostics, including a clean compatibility retry")



def compare_world(args, reference, work, world, terrain, rules, target, version=3337):
    a, b, reference_time, native_time = run_world_conversion(args, reference, work, world, terrain, rules, target)
    assert b"PortalRecords" in a[b"portals"], "The Nether portal must produce a LevelDB portal record"
    assert any(key.startswith(b"actorprefix") for key in a), "The painting must produce an actor"
    assert {b"map_3", b"map_19", b"map_42"} <= a.keys(), "Chunker must write all three saved maps"
    tiles = a[bytes(8) + b"1"]
    assert tiles.count(b"map_uuid") == 5, "The maps in both chest halves and the frame must be linked"
    monument_item = b"minecraft:filled_map\x02\x06\x00Damage\x03\x00"
    assert tiles.count(monument_item) == 2, "Monument maps must retain their Bedrock item variant"
    assert tiles.count(b"minecraft:enchanted_book") == 2 and tiles.count(b"\x09\x04\x00ench") == 4, (
        "Each chest half must store an enchanted book and enchanted armor"
    )
    assert b"RepairCost" in a[b"~local_player"], "Equipment must contain the repair cost"
    assert b"minecraft:splash_potion" in tiles and b"minecraft:arrow" in tiles, "Potions and arrows must be present"
    assert b"minecraft:shield" in tiles and b"minecraft:banner" in tiles, "Decorated inventory items must be present"
    assert "§lMes outils ⚒".encode() in tiles and "§6Cuir 😺".encode() in tiles and "§oSouvenir".encode() in tiles
    assert b"ItemFrame" in tiles and b"GlowItemFrame" in tiles, "Frames must become block entities"
    assert b"Music" in tiles and b"FlowerPot" in tiles, "Note blocks and pots must generate Bedrock block entities"
    assert b"ShulkerBox" in tiles and b"\x01\x06\x00facing\x05" in tiles, "Shulker box must face east"
    assert tiles.count(b"Banner") == 2 and b"\x03\x00rud" in tiles, "Both banner shapes must retain patterns"
    assert b"Ominous Banner" not in tiles, "Bedrock banners omit their Java custom name"
    if version >= 3578:
        assert b"\x01\x0e\x00DoingAnimation\x01" in tiles, "A powered dragon head must retain its animation"
    assert b"EndGateway" in tiles and b"EnderChest" in tiles and b"EndPortal" in tiles and b"\x04\x00Bell" in tiles
    assert "say Bonjour 😀".encode() in tiles and b"OutputSignal" in tiles and b"FuelAmount" in tiles
    assert "Notes 📖".encode() in tiles and "§6Page 😀".encode() in tiles
    assert b"\x03\x0a\x00totalPages\x02\x00\x00\x00" in tiles
    assert tiles.count(b"\x07\x00Beehive") == 2 and b"minecraft:bee" not in tiles
    assert tiles.count(b"\x0a\x00MobSpawner") == 3 and b"minecraft:zombie_pigman" in tiles and b"custom:unknown" in tiles
    assert "§c§lBonjour§o café 😀".encode() in tiles and "😀example.key-01e2".encode() in tiles
    if version >= 3463:
        assert b"HangingSign" in tiles and b"\x01\x07\x00IsWaxed\x01" in tiles
    assert tiles.count(b"\x03\x00Bed") == (2 if version >= 4903 else 1), (
        "The stored bed must be preserved, and Java 26.2 and later must also generate missing bed block entities"
    )
    assert bytes(8) + b"/\x05" in a, "The frame above the terrain must create a subchunk"
    assert struct.pack("<iiBb", 2, 0, 0x2F, 3) in a, "The frame must create a subchunk in its otherwise empty column"
    assert struct.pack("<iiBb", -32, 0, 0x2F, -1) in a, "The frame must create a subchunk in its otherwise empty region"
    assert_matching_records(a, b, work.name)
    return len(a), reference_time, native_time


def assert_matching_records(a, b, case):
    changed = []
    for key in sorted(a.keys() & b.keys()):
        if a[key] == b[key]:
            continue
        offset = next((i for i, (left, right) in enumerate(zip(a[key], b[key])) if left != right),
                      min(len(a[key]), len(b[key])))
        changed.append((key.hex(), offset, a[key][offset:offset + 24].hex(), b[key][offset:offset + 24].hex()))
    assert a == b, (case, a.keys() - b.keys(), b.keys() - a.keys(), changed)


def compare_real_columns(args, reference, work, terrain, rules, fixture):
    world = work / "source"
    create_world(world, player=False)
    # Keep untouched Anvil payloads at positions spanning multiple regions and block palettes.
    # These fixture columns contain terrain and banners without separate actors.
    selected = {
        "r.-1.-1.mca": {350, 351, 430, 495, 529, 559, 957},
        "r.-1.0.mca": {28, 62, 94, 126, 127, 157, 159, 190},
        "r.0.-1.mca": {289, 290, 291, 320, 928, 929},
        "r.0.0.mca": {96, 97, 128, 129, 160, 161, 193, 194, 553, 617},
    }
    copy_selected_columns(fixture, world, selected)
    a, b, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "20.80")
    assert len(a) > 500, "The real-world fixture must produce terrain"
    assert sum(value.count(b"\x06\x00Banner") for key, value in a.items() if key.endswith(b"1")) == 329
    assert_matching_records(a, b, work.name)
    print(f"{len(a):,} records from real-world Anvil columns matched Chunker byte for byte")


def copy_selected_columns(fixture, world, selected):
    with ZipFile(fixture) as archive:
        for name, slots in selected.items():
            path = Path("region") / name
            region = bytearray(archive.read(path.as_posix()))
            for slot in range(1024):
                if slot in slots:
                    assert struct.unpack_from(">I", region, slot * 4)[0], (name, slot)
                else:
                    struct.pack_into(">I", region, slot * 4, 0)
            (world / path).write_bytes(region)


def compare_real_block_entities(args, reference, work):
    world = work / "source"
    create_world(world, player=False, version=3837)
    terrain, rules = make_tables(reference, work, "1.20.5", 3837, 2259)
    fixture = ROOT / "cli/src/test/resources/integration/worlds/JAVA_1_20_5.zip"
    copy_selected_columns(fixture, world, {
        "r.-1.0.mca": {253},
        "r.0.-1.mca": {993},
        "r.0.0.mca": {32, 193, 224, 225, 226, 227, 289, 290, 320, 321, 322, 352, 353, 354,
                      384, 385, 386, 651, 652},
    })
    a, b, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "26.70")
    tiles = [value for key, value in a.items() if len(key) in (9, 13) and key.endswith(b"1")]
    assert sum(value.count(b"\x04\x00Sign") for value in tiles) == 271
    assert sum(value.count(b"\x0b\x00HangingSign") for value in tiles) == 203
    assert sum(value.count(b"\x0c\x00CommandBlock") for value in tiles) == 2
    assert sum(value.count(b"\x07\x00Beehive") for value in tiles) == 4
    assert sum(value.count(b"\x0c\x00DecoratedPot") for value in tiles) == 21
    assert sum(value.count(b"\x0a\x00MobSpawner") for value in tiles) == 1
    assert_matching_records(a, b, work.name)
    return terrain, rules


def compare_cushion(args, reference, work):
    version = 5023
    world = work / "source"
    create_world(world, player=False, version=version)
    position = sequence("Pos", 6, *(struct.pack(">d", value) for value in (8.5, 65.0, 7.5)))
    motion = sequence("Motion", 6, *(struct.pack(">d", value) for value in (0.25, 0.0, -0.5)))
    rotation = sequence("Rotation", 5, struct.pack(">f", 27.0), struct.pack(">f", -10.0))
    cushion = text("id", "minecraft:cushion") + text("color", "blue") + position + motion + rotation + b"\0"
    entities = compound("", integer("DataVersion", version),
                        tag(11, "Position", struct.pack(">iii", 2, 0, 0)), sequence("Entities", 10, cushion))
    write_region(world / "dimensions/minecraft/overworld/entities/r.0.0.mca", (0, entities))
    for release, protocol in (("26.30", 1001), ("26.40", 2168), ("26.70", 2259)):
        case = work / release
        case.mkdir()
        tables = make_tables(reference, case, "26.3", version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release)
        actors = [value for key, value in stock.items() if key.startswith(b"actorprefix")]
        if protocol >= 2168:
            assert len(actors) == 1 and b"minecraft:cushion" in actors[0]
            assert b"\x03\x07\0Variant\x04\0\0\0" in actors[0], "Blue dye uses reversed color index four"
        else:
            assert not actors, "Older targets omit the cushion"
        assert_matching_records(stock, native, release)
    print("Cushion color, position and rotation matched Chunker on all tested targets")



def compare_item_property_diagnostics(args, reference, work):
    for source, version, targets in (
        ("1.19.4", 3337, (("12", 361), ("20.80", 671))),
        ("26.4", 5128, (("20.50", 630), ("20.80", 671), ("26.70", 2259))),
    ):
        world = work / source / "source"
        create_world(world, player=False, version=version)
        components = version >= 3837
        slots = [
            item(version, "potion", 1, 0, potion="fast_chunk:unknown_potion"),
            item(version, "splash_potion", 1, 1, potion="long_night_vision"),
            item(version, "lingering_potion", 2, 2, potion="minecraft:luck"),
            item(version, "tipped_arrow", 3, 3, potion="fast_chunk:unknown_potion"),
            item(version, "diamond_chestplate", 1, 4, trim=("coast", "iron")),
            item(version, "diamond_chestplate", 1, 5, trim=("fast_chunk:unknown_pattern", "fast_chunk:unread_material")),
            item(version, "diamond_chestplate", 1, 6, trim=("coast", "fast_chunk:unknown_material")),
            item(version, "diamond_chestplate", 1, 7, trim=("minecraft:flow", "minecraft:resin")),
            item(version, "diamond_chestplate", 1, 8, trim=("minecraft:coast", "minecraft:resin")),
            item(version, "diamond_chestplate", 1, 9)[:-1] + compound("components" if components else "tag",
                compound("minecraft:trim" if components else "Trim", text("pattern", "coast"))) + b"\0",
            item(version, "goat_horn", 1, 10)[:-1] + compound("components" if components else "tag",
                text("minecraft:instrument" if components else "instrument", "fast_chunk:unknown_horn")) + b"\0",
            item(version, "suspicious_stew", 1, 11)[:-1] + compound("components" if components else "tag",
                sequence("minecraft:suspicious_stew_effects" if components else "effects", 10,
                    text("id", "regeneration") + integer("duration", 160) + b"\0",
                    text("id", "fast_chunk:unknown_effect") + b"\0",
                    text("id", "minecraft:regeneration") + integer("duration", 160) + b"\0")) + b"\0",
            item(version, "suspicious_stew", 1, 12)[:-1] + compound("components" if components else "tag",
                sequence("minecraft:suspicious_stew_effects" if components else "effects", 10,
                    text("id", "poison") + b"\0", text("id", "regeneration") + integer("duration", 77) + b"\0")) + b"\0",
            item(version, "suspicious_stew", 1, 13)[:-1] + compound("components" if components else "tag",
                sequence("minecraft:suspicious_stew_effects" if components else "effects", 10,
                    text("id", "fast_chunk:unknown_effect") + b"\0")) + b"\0",
        ]
        projectile = item(version, "spectral_arrow", 1)
        properties = [sequence("minecraft:charged_projectiles" if components else "ChargedProjectiles", 10, projectile)]
        if not components:
            properties.append(tag(1, "Charged", b"\1"))
        group = "components" if components else "tag"
        slots.append(item(version, "crossbow", 1, 14)[:-1] + compound(group, *properties) + b"\0")
        state = compound("minecraft:block_state" if components else "BlockStateTag", text("axis", "x"))
        slots.append(item(version, "oak_log", 1, 15)[:-1] + compound(group, state) + b"\0")
        inventory = sequence("Inventory", 10, *slots)
        metadata = [integer("DataVersion", version), compound("Version", integer("Id", version)),
                    text("LevelName", "Inventory property diagnostics")]
        if components:
            metadata.append(tag(11, "singleplayer_uuid", struct.pack(">IIIII", 4,
                            0x2EC5AD91, 0xDBA94CDD, 0xA72772C2, 0xE362D91C)))
            player = world / "players/data/2ec5ad91-dba9-4cdd-a727-72c2e362d91c.dat"
            player.parent.mkdir(parents=True)
            player.write_bytes(gzip.compress(compound("", integer("DataVersion", version), compound("data", inventory))))
        for release, protocol in targets:
            fields = list(metadata)
            if not components:
                fields.append(compound("Player", inventory))
            (world / "level.dat").write_bytes(gzip.compress(compound("", compound("Data", *fields))))
            target = work / source / release
            target.mkdir(parents=True)
            terrain, rules = make_tables(reference, target, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, target, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory properties to Bedrock {release}")
            assert b"minecraft:crossbow" in stock[b"~local_player"]
            assert b"minecraft:spectral_arrow" not in stock[b"~local_player"]
            if protocol != 361:
                assert b"Trim" in stock[b"~local_player"]
            direct = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, target / "direct"],
                                    capture_output=True, check=True)
            assert b"Missing potion mapping for fast_chunk:unknown_potion" in direct.stderr
            assert b"Missing trim pattern mapping for fast_chunk:unknown_pattern" in direct.stderr
            assert b"Missing trim material mapping for fast_chunk:unknown_material" in direct.stderr
            assert b"fast_chunk:unread_material" not in direct.stderr
            assert b"Missing horn mapping for fast_chunk:unknown_horn" in direct.stderr
            assert b"Missing effect mapping for fast_chunk:unknown_effect" in direct.stderr
            if version == 5128 and protocol == 630:
                assert b"Missing trim pattern mapping for FLOW" in direct.stderr
            if version == 5128 and protocol in (630, 671):
                assert b"Missing trim material mapping for RESIN" in direct.stderr
            print(f"Java {source} item properties matched Bedrock 1.{release} bytes and warnings")


def compare_downgrade_items(args, reference, work):
    version = 5128
    world = work / "source"
    create_world(world, player=False, version=version)
    empty = (item(version, "iron_spear", 1, 1)[:-1] + compound("components", compound("minecraft:unbreakable"),
             compound("minecraft:custom_data", integer("custom_marker", 1))) + b"\0")
    nested = [integer("slot", 0) + compound("item", item(version, "iron_spear", 1, damage=24)[:-1]) + b"\0",
              integer("slot", 1) + compound("item", item(version, "apple", 3)[:-1]) + b"\0"]
    shulker = (item(version, "purple_shulker_box", 1, 4)[:-1]
               + compound("components", sequence("minecraft:container", 10, *nested)) + b"\0")
    contents = sequence("Items", 10, item(version, "iron_spear", 1, 0), empty,
                        item(version, "iron_spear", 1, 2, damage=17, repair=8),
                        item(version, "apple", 2, 3), shulker, item(version, "oak_shelf", 5, 5))
    tile = (text("id", "minecraft:chest") + integer("x", 0) + integer("y", 64) +
            integer("z", 0) + contents + b"\0")
    chest = text("id", "minecraft:chest") + compound("properties", text("type", "single"), text("facing", "north"),
                                                     text("waterlogged", "false"))
    spawners = [
        text("id", "minecraft:mob_spawner") + integer("x", x) + integer("y", 64) +
        integer("z", 0) + compound("SpawnData", spawn_data) + b"\0"
        for x, spawn_data in enumerate((compound("entity", text("id", "minecraft:creaking")),
                                      text("id", "minecraft:fast_chunk_unknown")), 1)
    ]
    palette = [text("id", "minecraft:air") + b"\0", chest + b"\0", text("id", "minecraft:spawner") + b"\0"]
    state = sequence("palette", 10, *palette) + tag(12, "data", struct.pack(">IQ", 256, 0x221) + bytes(8 * 255))
    section = (tag(1, "Y", b"\x04") + compound("block_states", state) +
               compound("biomes", sequence("palette", 8, nbt_string("minecraft:plains"))) + b"\0")
    chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section),
                     sequence("block_entities", 10, tile, *spawners))
    write_region(world / "dimensions/minecraft/overworld/region/r.0.0.mca", (0, chunk))

    uuid = tag(11, "singleplayer_uuid", struct.pack(">IIIII", 4, 0x2EC5AD91, 0xDBA94CDD, 0xA72772C2, 0xE362D91C))
    level = compound("", compound("Data", integer("DataVersion", version), compound("Version", integer("Id", version)),
                                  text("LevelName", "Downgraded items"), uuid))
    (world / "level.dat").write_bytes(gzip.compress(level))
    player = world / "players/data/2ec5ad91-dba9-4cdd-a727-72c2e362d91c.dat"
    player.parent.mkdir(parents=True)
    data = compound("data", sequence("Inventory", 10, item(version, "sulfur_cube_spawn_egg", 5, 0)))
    player.write_bytes(gzip.compress(compound("", integer("DataVersion", version), data)))

    for release, protocol in (("20.50", 630), ("20.80", 671)):
        target = work / release
        (target / "rules").mkdir(parents=True)
        terrain, rules = make_tables(reference, target / "rules", "26.4", version, protocol)
        a, b, _, _ = run_world_conversion(args, reference, target, world, terrain, rules, release, "26.4")
        assert_matching_records(a, b, release)
        assert any(b"minecraft:apple" in value for value in a.values())
        assert all(b"minecraft:iron_spear" not in value for value in a.values())
        direct = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, target / "direct"],
                                capture_output=True, check=True)
        assert b"Missing item mapping for ChunkerItemStack" in direct.stderr
        assert b"Missing entity type mapping for SULFUR_CUBE" in direct.stderr
        assert b"Missing entity type mapping for CREAKING" in direct.stderr
        assert b"Missing entity type mapping for minecraft:fast_chunk_unknown" in direct.stderr
        print(f"Java 26.4 missing inventory items match stock Bedrock 1.{release} bytes and warnings")
        if protocol == 671:
            remapped = target / "remapped"
            remapped.mkdir()
            mappings = {"items": [{"old_identifier": "minecraft:iron_spear",
                                    "new_identifier": "minecraft:wooden_sword"}]}
            (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
            expected, actual, _, _ = run_world_conversion(args, reference, remapped, world, terrain, rules,
                release, "26.4", {"blockMappings": mappings})
            assert b"minecraft:wooden_sword" in expected[bytes(8) + b"1"]
            assert_matching_records(expected, actual, "downgrade after item remapping")


def compare_adventure_inventory(args, reference, work):
    for source, version, release, protocol in (
        ("1.8.8", 0, "12", 361),
        ("1.19.4", 3337, "20.80", 671),
        ("26.4", 5128, "20.80", 671),
        ("26.4", 5128, "26.70", 2259),
    ):
        case = work / (source + "-" + release)
        world = case / "source"
        if version == 0:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837

        def restriction(key, names):
            if components:
                return compound("minecraft:" + ("can_place_on" if key == "CanPlaceOn" else "can_break"),
                                sequence("predicates", 10, *(text("blocks", name) + b"\0" for name in names)))
            return sequence(key, 8, *(nbt_string(name) for name in names))

        def stack(name, slot, *properties):
            base = item(version, name, 1, slot)
            return base[:-1] + compound("components" if components else "tag", *properties) + b"\0"

        metadata = [integer("version", 19133), text("generatorName", "default"),
                    text("LevelName", "Adventure item restrictions")]
        if version:
            metadata.extend((integer("DataVersion", version), compound("Version", integer("Id", version))))
        display = text("minecraft:custom_name", '{"text":"Adventure"}') if components else compound(
            "display", text("Name", '{"text":"Adventure"}' if version else "Adventure"))
        ignored = [compound("minecraft:unbreakable"), compound("minecraft:attribute_modifiers"),
                   compound("minecraft:custom_data", integer("custom_marker", 1))] if components else [
                   tag(1, "Unbreakable", b"\x01"), sequence("AttributeModifiers", 10), integer("CustomModelData", 3)]
        entries = [
            stack("diamond_pickaxe", 0, display, *ignored,
                  restriction("CanDestroy", ("minecraft:stone", "minecraft:stone", "minecraft:air", "minecraft:missing_block")),
                  restriction("CanPlaceOn", ("minecraft:grass_block" if version else "minecraft:grass",
                                             "example:terrain", *(("minecraft:oak_shelf",) if components else ())))),
            stack("stone", 1, restriction("CanPlaceOn", ()), restriction("CanDestroy", ("minecraft:missing_block",))),
            stack("stick", 2, restriction("CanDestroy", ("minecraft:stone",))),
            stack("stick", 3, restriction("CanPlaceOn", ("minecraft:stone",)),
                  integer("minecraft:repair_cost" if components else "RepairCost", 7)),
        ]
        if components:
            uuid = "2ec5ad91-dba9-4cdd-a727-72c2e362d91c"
            metadata.append(tag(11, "singleplayer_uuid", struct.pack(">IIIII", 4,
                            0x2EC5AD91, 0xDBA94CDD, 0xA72772C2, 0xE362D91C)))
            player = world / "players" / "data" / (uuid + ".dat")
            player.parent.mkdir(parents=True)
            data = compound("data", sequence("Inventory", 10, *entries))
            player.write_bytes(gzip.compress(compound("", integer("DataVersion", version), data)))
        else:
            metadata.append(compound("Player", sequence("Inventory", 10, *entries)))
        (world / "level.dat").write_bytes(gzip.compress(compound("", compound("Data", *metadata))))
        tables = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release, source)
        assert_matching_records(stock, native, "Adventure inventory " + source)
        assert b"CanPlaceOn" in stock[b"~local_player"] and b"CanDestroy" in stock[b"~local_player"]
        if source == "26.4" and release == "20.80":
            remapped = case / "remapped"
            remapped.mkdir()
            mappings = {"identifiers": [{"old_identifier": "minecraft:stone",
                                         "new_identifier": "example:remapped_stone"}]}
            (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
            (world / "converter_settings.chunker.json").write_text('{"customIdentifiers": false}', encoding="utf-8")
            stock, native, _, _ = run_world_conversion(args, reference, remapped, world, *tables, release, source,
                                                        {"blockMappings": mappings, "customIdentifiers": False})
            assert_matching_records(stock, native, "Adventure inventory with block remaps")
            assert b"example:remapped_stone" in stock[b"~local_player"]
        print(f"Java {source} Adventure item restrictions matched Bedrock 1.{release}")


def write_lodestone_world(world, version):
    create_world(world, player=False, version=version)
    components = version >= 3837

    def compass(slot, coords, dimension, tracked=True, name="compass"):
        base = item(version, name, 1, slot)
        if components:
            data = [tag(1, "tracked", bytes([tracked]))]
            if coords is not None:
                data.append(compound("target", text("dimension", dimension),
                                     tag(11, "pos", struct.pack(">Iiii", 3, *coords))))
            properties = compound("components", compound("minecraft:lodestone_tracker", *data))
        else:
            data = [tag(1, "LodestoneTracked", bytes([tracked])), text("LodestoneDimension", dimension)]
            if coords is not None:
                data.append(compound("LodestonePos", *(integer(axis, coordinate) for axis, coordinate in zip("XYZ", coords))))
            properties = compound("tag", *data)
        return base[:-1] + properties + b"\0"

    coordinates = (-28, 72, 81)
    other = (coordinates[0] + 1, *coordinates[1:])
    nether = "minecraft:the_nether"
    primary = compass(0, coordinates, nether)
    # Both inventories encounter the three positions in the same order, independent of thread scheduling.
    inventory = sequence("Inventory", 10, primary, compass(6, coordinates, nether, tracked=False),
                         compass(150, other, "minecraft:overworld"), compass(8, None, nether))
    metadata = [integer("DataVersion", version), compound("Version", integer("Id", version)),
                text("LevelName", "Lodestone positions")]
    if version >= 4786:
        metadata.append(tag(11, "singleplayer_uuid", struct.pack(">IIIII", 4,
                            0x2EC5AD91, 0xDBA94CDD, 0xA72772C2, 0xE362D91C)))
        player = world / "players" / "data" / "2ec5ad91-dba9-4cdd-a727-72c2e362d91c.dat"
        player.parent.mkdir(parents=True)
        data = compound("data", inventory)
        player.write_bytes(gzip.compress(compound("", integer("DataVersion", version), data)))
    else:
        metadata.extend((compound("WorldGenSettings"), compound("Player", inventory)))
    (world / "level.dat").write_bytes(gzip.compress(compound("", compound("Data", *metadata))))

    properties_key = "properties" if version >= 5128 else "Properties"
    name_key = "id" if version >= 5128 else "Name"
    palette = [text(name_key, "minecraft:air") + b"\0",
               text(name_key, "minecraft:chest") + compound(properties_key, text("facing", "north"),
                     text("type", "single"), text("waterlogged", "false")) + b"\0"]
    states = sequence("palette", 10, *palette) + tag(12, "data", struct.pack(">IQ", 256, 1) + bytes(8 * 255))
    biomes = compound("biomes", sequence("palette", 8, nbt_string("minecraft:plains")))
    section = tag(1, "Y", b"\4") + compound("block_states", states) + biomes + b"\0"
    chest_items = sequence("Items", 10, primary, compass(1, coordinates, nether, tracked=False),
                           compass(2, other, "test:unknown_dimension", name="stick"),
                           compass(3, other, "minecraft:overworld"), compass(4, coordinates, nether))
    chest = (text("id", "minecraft:chest") + integer("x", 0) + integer("y", 64) +
             integer("z", 0) + chest_items + b"\0")
    chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section),
                     sequence("block_entities", 10, chest))
    region = world / ("dimensions/minecraft/overworld/region" if version >= 4786 else "region")
    write_region(region / "r.0.0.mca", (0, chunk))


def compare_downgrade_frame_and_sherds(args, reference, work):
    version = 3837
    source = "1.20.5"
    world = work / "source"
    create_world(world, player=False, version=version)
    palette = [text("Name", "minecraft:" + name) + b"\0"
               for name in ("air", "decorated_pot", "potted_cherry_sapling")]
    states = sequence("palette", 10, *palette) + tag(12, "data", struct.pack(">IQ", 256, 0x201) + bytes(8 * 255))
    section = (tag(1, "Y", b"\4") + compound("block_states", states) +
               compound("biomes", sequence("palette", 8, nbt_string("minecraft:plains"))) + b"\0")
    sherds = sequence("sherds", 8, *(nbt_string("minecraft:" + name) for name in
                      ("brick", "angler_pottery_sherd", "arms_up_pottery_sherd", "brick")))
    pot = text("id", "minecraft:decorated_pot") + integer("x", 0) + integer("y", 64) + integer("z", 0) + sherds + b"\0"
    terrain_column = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                              text("Status", "minecraft:full"), sequence("sections", 10, section),
                              sequence("block_entities", 10, pot))
    entities = compound("", integer("DataVersion", version), tag(11, "Position", struct.pack(">iii", 2, 0, 0)),
                        sequence("Entities", 10, item_frame(version, "glow_item_frame", 1, 64, 0, 2,
                                 item(version, "potion", 1, potion="fast_chunk:unknown_potion"))))
    write_region(world / "region/r.0.0.mca", (0, terrain_column))
    write_region(world / "entities/r.0.0.mca", (0, entities))
    for release, protocol in (("16", 407), ("19.70", 575), ("20.80", 671)):
        target = work / release
        target.mkdir()
        terrain, rules = make_tables(reference, target, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, target, world, terrain, rules, release, source)
        assert_matching_records(stock, native, "glowing frame and decorated-pot downgrade")
        direct = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, target / "direct"],
                                capture_output=True, check=True)
        assert b"Missing potion mapping for fast_chunk:unknown_potion" in direct.stderr
        if protocol == 407:
            assert b"Missing block entity mapping for BedrockGlowItemFrameBlockEntity" in direct.stderr
            assert b"Missing block mapping for ChunkerBlockIdentifier{type=CHERRY_SAPLING," in direct.stderr
        if protocol == 575:
            assert b"identifier=ANGLER_POTTERY_SHERD, properties={}" in direct.stderr
        print(f"Java {source} glowing frames, flower pots and sherds matched Bedrock 1.{release} bytes and warnings")


def compare_lodestone_compasses(args, reference, work):
    for source, version, targets in (
        ("1.19.4", 3337, (("12", 361), ("16", 407), ("20.80", 671))),
        ("26.4", 5128, (("20.80", 671), ("26.70", 2259))),
    ):
        world = work / source / "source"
        write_lodestone_world(world, version)
        for release, protocol in targets:
            case = work / source / release
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            compress_terrain_mappings(terrain)
            def normalize_lodestone_warning(value):
                return re.sub(r"(?<=ChunkerLodestoneData\{dimension=)[^,]+", "<dimension>", value)

            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source,
                                                         normalize_warning=normalize_lodestone_warning)
            assert_matching_records(stock, native, f"lodestone positions in Java {source} to Bedrock 1.{release}")
            tracks = sorted(key for key in native if key.startswith(b"PosTrackDB-"))
            if protocol >= 407:
                assert tracks == [f"PosTrackDB-0x{id:08x}".encode() for id in (1, 2, 3)]
                assert b"0x00000003" in native[b"PositionTrackDB-LastId"]
                assert native[b"~local_player"].count(b"trackingHandle") == 3
                assert native[bytes(8) + b"1"].count(b"trackingHandle") == 5
            else:
                assert not tracks
                assert b"trackingHandle" not in native[b"~local_player"]
                result = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, case / "direct"],
                                        capture_output=True, check=True)
                assert b"ChunkerLodestoneData{dimension=minecraft:the_nether, x=-28, y=72, z=81" in result.stderr
                assert b"ChunkerLodestoneData{dimension=minecraft:overworld, x=-27, y=72, z=81" in result.stderr
            print(f"Java {source} lodestone compasses matched Bedrock 1.{release} LevelDB records")

            if source == "26.4" and protocol == 2259:
                remapped = case / "remapped"
                remapped.mkdir()
                mapping = {"items": [{"old_identifier": "minecraft:compass", "new_identifier": "minecraft:clock"}]}
                (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")
                stock, native, _, _ = run_world_conversion(args, reference, remapped, world, terrain, rules, release,
                                                             source, {"blockMappings": mapping})
                assert_matching_records(stock, native, "lodestone compasses remapped to clocks")
                assert b"minecraft:clock" in native[b"~local_player"]
                assert native[b"~local_player"].count(b"trackingHandle") == 3


def compare_numeric_potions(args, reference, work):
    world = work / "source"
    values = [high | splash | potion for high in (0x0000, 0x2000, 0x8000, 0xBF80)
              for splash in (0, 0x4000) for potion in range(128)]
    create_numeric_potion_world(world, values)
    for release, protocol in (("12", 361), ("20.80", 671)):
        target = work / release
        target.mkdir()
        tables = make_tables(reference, target, "1.8.8", 0, protocol)
        if protocol == 671:
            terrain, rules = tables
            compress_terrain_mappings(terrain)
            packed = terrain.read_bytes()
            assert packed.startswith(b"FCBZ")
            truncated = target / "truncated.fcb"
            truncated.write_bytes(packed[:-1])
            result = subprocess.run([args.native, "java-bedrock-world", world, truncated, rules, target / "invalid"],
                                    capture_output=True)
            assert result.returncode != 0 and b"Invalid compressed block mappings" in result.stderr
        stock, native, _, _ = run_world_conversion(args, reference, target, world, *tables, release, "1.8.8")
        assert_matching_records(stock, native, f"numeric potion metadata to Bedrock 1.{release}")
        assert b"minecraft:splash_potion" in stock[b"~local_player"]
        assert b"Old splash potion" in stock[b"~local_player"]
        assert sum(value.count(b"minecraft:splash_potion") for key, value in stock.items() if key.endswith(b"1")) == 512
        print(f"Java 1.8.8 potion metadata matched Bedrock 1.{release} for all 256 potion and splash combinations")

        if protocol == 671:
            remapped = target / "remapped"
            remapped.mkdir()
            mappings = {"items": [
                {"old_identifier": "minecraft:potion", "new_identifier": "minecraft:glass_bottle",
                 "old_state_values": {"data": -15355}},
                {"old_identifier": "minecraft:potion", "new_identifier": "minecraft:stick",
                 "old_state_values": {"data": 0x4005}},
            ]}
            (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
            stock, native, _, _ = run_world_conversion(args, reference, remapped, world, *tables,
                release, "1.8.8", {"blockMappings": mappings})
            assert_matching_records(stock, native, "numeric potion metadata with explicit item remaps")
            assert b"minecraft:glass_bottle" in stock[b"~local_player"]
            assert any(b"minecraft:stick" in value for key, value in stock.items() if key.endswith(b"1"))


def compare_downgrade_legacy_items(args, reference, work):
    version = 1343
    source = "1.12.2"
    world = work / "source"
    create_numeric_world(world, version)
    unavailable = text("id", "minecraft:structure_void") + tag(1, "Count", b"\x03")
    variant = unavailable + tag(2, "Damage", struct.pack(">h", 1)) + tag(1, "Slot", b"\x01")
    variant += compound("tag", tag(2, "Damage", struct.pack(">h", 7)), integer("RepairCost", 2)) + b"\0"
    unknown_numeric = (tag(2, "id", struct.pack(">h", 217)) + tag(1, "Count", b"\x03") +
                       tag(1, "Slot", b"\x03") + b"\0")
    inventory = sequence("Inventory", 10, unavailable + tag(1, "Slot", b"\0") + b"\0", variant,
                         item(version, "apple", 2, 2), unknown_numeric)
    metadata = compound("Data", integer("version", 19133), text("generatorName", "default"),
                        text("LevelName", "Legacy missing items"), integer("DataVersion", version),
                        compound("Version", integer("Id", version)), compound("Player", inventory))
    (world / "level.dat").write_bytes(gzip.compress(compound("", metadata)))
    terrain, rules = make_tables(reference, work, source, version, 361)
    stock, native, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "12", source)
    assert_matching_records(stock, native, "legacy inventory items absent from Bedrock")
    data = stock[b"~local_player"]
    assert b"minecraft:apple" in data and b"minecraft:structure_void" not in data
    direct = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, work / "direct"],
                            capture_output=True, check=True)
    assert b"Missing item mapping for ChunkerItemStack" in direct.stderr
    assert b"Missing item mapping for {id:217s,Count:3b,Slot:3b}" in direct.stderr
    print("Java 1.12.2 missing inventory items with legacy metadata match stock Bedrock 1.12.0 bytes and warnings")


def compare_recent_block_entities(args, reference, work, targets=None):
    version = 5128
    world = work / "source"
    create_world(world, player=False, version=version)
    crafter = (sequence("Items", 10, item(version, "apple", 2, 0), item(version, "stick", 1, 8))
               + tag(11, "disabled_slots", struct.pack(">Iiii", 3, 1, 3, 6))
               + integer("crafting_ticks_remaining", 4))
    shelf = sequence("Items", 10, item(version, "apple", 2, 2), item(version, "iron_sword", 1, 0))
    jigsaw = (text("name", "fast_chunk:test") + text("target", "minecraft:empty")
              + text("pool", "fast_chunk:pool") + text("final_state", "minecraft:stone")
              + text("joint", "aligned") + integer("selection_priority", 7) + integer("placement_priority", -2))
    blocks = [
        ("crafter", "crafter", crafter, ()),
        ("oak_shelf", "shelf", shelf, ()),
        ("waxed_exposed_copper_golem_statue", "copper_golem_statue", b"",
         (("copper_golem_pose", "running"), ("facing", "north"), ("waterlogged", "false"))),
        ("trial_spawner", "trial_spawner", b"", ()),
        ("vault", "vault", b"", ()),
        ("creaking_heart", "creaking_heart", b"", ()),
        ("potent_sulfur", "potent_sulfur", b"", ()),
        ("jigsaw", "jigsaw", jigsaw, ()),
        ("moving_piston", "piston", integer("facing", 3), ()),
        ("sticky_piston", None, b"", ()),
        ("pale_oak_planks", None, b"", ()),
    ]
    palette = [text("id", "minecraft:air") + b"\0"]
    tiles = []
    packed = 0
    for x, (block, entity, extra, properties) in enumerate(blocks):
        state = text("id", "minecraft:" + block)
        if properties:
            state += compound("properties", *(text(name, value) for name, value in properties))
        palette.append(state + b"\0")
        if entity:
            tiles.append(text("id", "minecraft:" + entity) + integer("x", x) + integer("y", 64) +
                         integer("z", 0) + extra + b"\0")
        packed |= (x + 1) << (x * 4)
    state = sequence("palette", 10, *palette) + tag(12, "data", struct.pack(">IQ", 256, packed) + bytes(8 * 255))
    section = (tag(1, "Y", b"\x04") + compound("block_states", state) +
               compound("biomes", sequence("palette", 8, nbt_string("minecraft:plains"))) + b"\0")
    chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section),
                     sequence("block_entities", 10, *tiles))
    write_region(world / "dimensions/minecraft/overworld/region/r.0.0.mca", (0, chunk))
    if targets is None:
        targets = ALL_BEDROCK_TARGETS if args.matrix else [("20.50", 630), ("20.80", 671), ("26.70", 2259)]
    for release, protocol in targets:
        case = work / release
        case.mkdir()
        tables = make_tables(reference, case, "26.4", version, protocol)
        compress_terrain_mappings(tables[0])
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release, desktop_source="26.4")
        if protocol == 2259:
            entities = stock[bytes(8) + b"1"]
            for name in (b"Crafter", b"Shelf", b"CopperGolemStatue", b"TrialSpawner", b"Vault",
                         b"CreakingHeart", b"PotentSulfurBlock", b"JigsawBlock", b"PistonArm"):
                assert name in entities, f"The fixture must preserve {name!r}"
            assert b"\x02\x0e\0disabled_slotsJ\0" in entities
            assert b"\x03\x04\0Pose\x02\0\0\0" in entities
        assert_matching_records(stock, native, release)
        if protocol == 671:
            remapped = case / "remapped"
            remapped.mkdir()
            mappings = {"identifiers": [{"old_identifier": "minecraft:pale_oak_planks",
                                         "new_identifier": "minecraft:oak_planks"}]}
            (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
            expected, actual, _, _ = run_world_conversion(args, reference, remapped, world, *tables, release,
                desktop_source="26.4", desktop_options={"blockMappings": mappings})
            assert b"minecraft:oak_planks" in expected[bytes(8) + b"/\x04"]
            assert_matching_records(expected, actual, "downgrade after block remapping")
            (world / "block_mappings.chunker.json").unlink()
    print("Recent block entities and downgrade diagnostics matched Chunker on all tested targets")



def compare_cave_experiment(args, reference, work):
    version = 2730
    world = work / "source"
    create_flattened_world(world, version, cave_experiment=True)
    for release, protocol, lower_index in (("17", 440, 0), ("17.30", 465, 252), ("20.80", 671, 252)):
        case = work / release
        case.mkdir()
        tables = make_tables(reference, case, "1.17.1", version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release)
        assert bytes(8) + bytes([0x2F, lower_index]) in stock, "The datapack must preserve negative subchunks"
        assert_matching_records(stock, native, release)
    print("Java 1.17.1 Caves & Cliffs datapack matched Chunker on all tested targets")



def compare_converter_settings(args, reference, work, terrain, rules):
    world = work / "source"
    create_world(world, empty_section=True, painting_x=15)
    config = world / "converter_settings.chunker.json"
    config.write_text('{"mapConversion": false, "lootTableConversion": false, "discardEmptyChunks": true, '
                      '"blockConnections": false, "customIdentifiers": false}', encoding="utf-8")
    stock, native, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "20.80")
    assert not any(key.startswith(b"map_") for key in stock), "Map data is disabled"
    tiles = stock[bytes(8) + b"1"]
    assert b"LootTable" not in tiles, "Chest loot tables are disabled"
    assert b"custom:unknown" not in tiles, "Custom entity identifiers are disabled"
    assert bytes(8) + bytes([0x2F, 12]) not in stock, "The empty subchunk is discarded"
    assert_matching_records(stock, native, work.name)
    config.write_text('{"blockConnections":', encoding="utf-8")
    output = work / "unsupported-option"
    result = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, output],
                            capture_output=True, check=False)
    assert result.returncode == 1 and b"Invalid converter settings" in result.stderr
    assert not output.exists()
    print("Map, loot table, block connection, custom identifier and empty subchunk settings matched Chunker")



def compare_disabled_items(args, reference, work):
    world = work / "source"
    create_world(world, version=3837)
    (world / "converter_settings.chunker.json").write_text('{"itemConversion": false}', encoding="utf-8")
    tables = make_tables(reference, work, "1.20.5", 3837, 2259)
    stock, native, _, _ = run_world_conversion(args, reference, work, world, *tables, "26.70")
    assert b"minecraft:apple" not in stock[b"~local_player"]
    assert b"minecraft:apple" not in stock[bytes(8) + b"1"]
    assert_matching_records(stock, native, work.name)
    print("Disabling item conversion matched Chunker across player data and block entities")



def compare_disabled_legacy_connections(args, reference, work):
    version = 1241
    world = work / "source"
    create_numeric_world(world, version)
    (world / "converter_settings.chunker.json").write_text('{"blockConnections": false}', encoding="utf-8")

    def column(x, wall_x):
        blocks = bytearray(4096)
        blocks[16 + wall_x] = 139
        section = (tag(1, "Y", b"\0") + tag(7, "Blocks", struct.pack(">I", 4096) + blocks) +
                   tag(7, "Data", struct.pack(">I", 2048) + bytes(2048)) + b"\0")
        biomes = tag(7, "Biomes", struct.pack(">I", 256) + bytes([1] * 256))
        return compound("", integer("DataVersion", version), compound(
            "Level", integer("xPos", x), integer("zPos", 0), tag(1, "TerrainPopulated", b"\1"),
            sequence("Sections", 10, section), biomes
        ))

    write_region(world / "region/r.0.0.mca", (0, column(0, 15)), (1, column(1, 0)))
    mapping, metadata = make_tables(reference, work, "1.12.1", version, 671)
    stock, native, _, _ = run_world_conversion(args, reference, work, world, mapping, metadata, "20.80")
    assert bytes(8) + bytes([0x2F, 0]) in stock, "The fixture must exercise the wall palette"
    assert_matching_records(stock, native, work.name)
    print("Disabling connections across legacy Anvil columns matched Chunker")



def compare_numeric_block_remapping(args, reference, work):
    version = 1241
    source = "1.12.1"
    world = work / "source"
    create_numeric_world(world, version)
    mappings = {"identifiers": [
        {"old_identifier": "minecraft:wool", "old_state_values": {"data": 14},
         "new_identifier": "minecraft:diamond_block"},
        {"old_identifier": "minecraft:log", "new_identifier": "minecraft:stripped_oak_log"},
        {"old_identifier": "minecraft:cobblestone_wall", "new_identifier": "minecraft:brick_wall"},
        {"old_identifier": "minecraft:stone", "old_state_values": {"data": 1},
         "new_identifier": "example:granite", "new_state_values": {"variant": 4}},
    ], "items": [
        {"old_identifier": "minecraft:apple", "old_state_values": {"data": 3},
         "new_identifier": "minecraft:gold_ingot", "new_state_values": {"data": 7}},
        {"old_identifier": "minecraft:fish", "old_state_values": {"data": 1},
         "new_identifier": "minecraft:emerald"},
    ]}

    def item(slot, item_id, damage):
        identifier = text("id", item_id) if isinstance(item_id, str) else tag(2, "id", struct.pack(">h", item_id))
        return (identifier + tag(2, "Damage", struct.pack(">h", damage)) + tag(1, "Count", b"\x03") +
                tag(1, "Slot", bytes([slot])) + b"\0")

    def column(x, entries):
        blocks, data = bytearray(4096), bytearray(2048)
        for index, block, variant in entries:
            blocks[index] = block
            data[index // 2] |= variant << ((index % 2) * 4)
        section = (tag(1, "Y", b"\0") + tag(7, "Blocks", struct.pack(">I", 4096) + blocks) +
                   tag(7, "Data", struct.pack(">I", 2048) + data) + b"\0")
        biomes = tag(7, "Biomes", struct.pack(">I", 256) + bytes([1] * 256))
        chest = (text("id", "minecraft:chest") + integer("x", 4) + integer("y", 0) + integer("z", 0) +
                 sequence("Items", 10, item(0, 260, 3), item(1, 35, 14), item(2, 35, 4),
                          item(3, "minecraft:fish", 1), item(4, "minecraft:fish", 2)) + b"\0")
        tiles = sequence("TileEntities", 10, chest) if x == 0 else b""
        return compound("", integer("DataVersion", version), compound(
            "Level", integer("xPos", x), integer("zPos", 0), tag(1, "TerrainPopulated", b"\1"),
            sequence("Sections", 10, section), biomes, tiles
        ))

    write_region(world / "region/r.0.0.mca",
                 (0, column(0, [(0, 35, 14), (1, 35, 4), (2, 17, 8), (3, 1, 1), (4, 54, 2), (31, 139, 0)])),
                 (1, column(1, [(16, 139, 0), (17, 139, 1)])))
    for release, protocol in (
            ("12", 361), ("13", 388), ("17.30", 465), ("18.30", 503), ("20.80", 671), ("26.70", 2259)):
        wall = "minecraft:brick_wall" if protocol >= 2259 else "minecraft:cobblestone_wall"
        mappings["identifiers"][2]["new_identifier"] = wall
        wall_states = {"wall_block_type": "cobblestone"} if protocol < 2259 else {}
        mappings["identifiers"][2]["new_state_values"] = {"data": 0} if protocol < 388 else wall_states
        (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
        case = work / release
        case.mkdir()
        tables = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release,
                                                     desktop_source=source, desktop_options={"blockMappings": mappings})
        palette = stock[bytes(8) + b"/\0"]
        log_state = b"pillar_axis\x01\0z" if protocol >= 388 else b"\x02\x03\0val"
        for marker in (b"minecraft:diamond_block", b"minecraft:stripped_oak_log", log_state, b"example:granite", wall.encode()):
            assert marker in palette, marker
        if protocol >= 465:
            assert b"wall_connection_type_east" in palette
        assert palette.count(b"minecraft:diamond_block") == 1
        assert b"minecraft:yellow_wool" in palette or b"minecraft:wool" in palette
        inventory = stock[bytes(8) + b"1"]
        assert b"minecraft:gold_ingot" in inventory and b"minecraft:diamond_block" in inventory
        assert b"minecraft:emerald" in inventory
        assert b"minecraft:tropical_fish" in inventory or b"minecraft:clownfish" in inventory
        assert b"\x06\x00Damage\x07\0" in inventory
        assert_matching_records(stock, native, f"Bedrock 1.{release} numeric remapping")
    print("Numeric remapping preserved metadata, log axes, wall connections and chest inventories byte for byte")


def compare_numeric_worlds(args, reference, work):
    for source, version in EARLY_SOURCES:
        world = work / f"numeric-{source}"
        create_numeric_world(world, version)
        targets = [("20.80", 671)]
        if version in (0, 922, 1241):
            targets.append(("12", 361))
        for release, protocol in targets:
            with TemporaryDirectory(dir=work) as directory:
                case = Path(directory)
                tables = make_tables(reference, case, source, version, protocol)
                stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release)
                tiles = stock[bytes(8) + bytes([0x31])]
                assert b"Chest" in tiles and b"ItemFrame" in tiles and b"minecraft:apple" in tiles
                assert_matching_records(stock, native, source)
                print(f"Java {source} to Bedrock 1.{release}: {len(stock)} numeric world records matched byte for byte")



def compare_legacy_targets(args, reference, work, source_world, source, version, targets):
    for release, protocol in targets:
        with TemporaryDirectory(dir=work) as directory:
            case = Path(directory)
            mapping, metadata = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, source_world, mapping, metadata, release)
            column = bytes(8)
            biomes = 0x2D if protocol < 465 or protocol >= 10000 else 0x2B
            assert column + bytes([biomes]) in stock, "The fixture must exercise version-specific biome records"
            assert column + bytes([0x31]) in stock, "The fixture must exercise block entities"
            assert_matching_records(stock, native, release)
            if protocol == 11420:
                mismatched = work / "bedrock-1.14.20.nbt"
                mismatched.write_bytes(metadata.read_bytes())
            if protocol == 389:
                output = case / "mixed-table-output"
                result = subprocess.run([args.native, "java-bedrock-world", source_world, mapping,
                                         work / "bedrock-1.14.20.nbt", output], capture_output=True, check=False)
                assert result.returncode == 1 and b"target different conversion versions" in result.stderr
                assert not output.exists()
            print(f"Java {source} to Bedrock 1.{release}: {len(stock)} world records matched byte for byte")



def compare_complete_world(args, reference, work, terrain, rules, source, release, legacy_actors=False, desktop=False):
    world = work / "source"
    world.mkdir(parents=True)
    fixture = ROOT / "cli/src/test/resources/integration/worlds" / ("JAVA_" + source.replace(".", "_") + ".zip")
    with ZipFile(fixture) as archive:
        archive.extractall(world)
    a, b, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, release,
                                       desktop_source=source if desktop else None,
                                       normalize_warning=normalize_item_block_entity_warning if desktop else None)
    if legacy_actors:
        assert any(key[-1] == 0x32 and value for key, value in a.items()), "Expected legacy actor records"
        assert_matching_records(a, b, work.name)
        print(f"Complete Java {source} to Bedrock 1.{release}: {len(a):,} records matched byte for byte")
        return
    actor_count = sum(key.startswith(b"actorprefix") for key in a)
    assert actor_count > 50, "The complete world must exercise actor IDs across columns"
    assert_matching_records({k: v for k, v in a.items() if not k.startswith((b"actorprefix", b"digp"))},
                            {k: v for k, v in b.items() if not k.startswith((b"actorprefix", b"digp"))}, work.name)
    subprocess.run([*reference, "WorldReference", "compare-actors", work / "expected/db", work / "native/db"], check=True)
    print(f"Complete Java {source} to Bedrock 1.{release}: {len(a):,} records matched with actor IDs normalized")


def compare_world_remapping(args, reference, work):
    version = 3337
    world = work / "source"
    create_world(world, player=False)
    write_maps(world, version)
    player = compound("Player", text("Dimension", "minecraft:overworld"),
                      sequence("Inventory", 10, filled_map(version, 19, 8)))
    (world / "level.dat").write_bytes(gzip.compress(compound("", compound(
        "Data", integer("DataVersion", version), compound("Version", integer("Id", version)),
        text("LevelName", "Remapped dimensions"), compound("WorldGenSettings"), player
    ))))
    write_region(world / "DIM-1/poi/r.0.0.mca",
                 (0, portal_poi(version, [(x, y, 0) for y in range(64, 67) for x in (2, 3)])))
    dimensions = {"minecraft:overworld": "minecraft:the_end", "minecraft:the_nether": "minecraft:overworld"}
    biomes = {"minecraft:plains": "minecraft:hell", "minecraft:hell": "minecraft:the_end"}
    (world / "dimension_mappings.chunker.json").write_text(json.dumps(dimensions), encoding="utf-8")
    (world / "biome_mappings.chunker.json").write_text(json.dumps(biomes), encoding="utf-8")
    terrain, rules = make_tables(reference, work, "1.19.4", version, 671)
    stock, native, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "20.80",
                                                desktop_source="1.19.4", desktop_options={
                                                    "dimensionMappings": dimensions, "biomeMappings": biomes
                                                })
    column = bytes(8)
    end_key = column + struct.pack("<I", 2)
    assert end_key + b"/\x04" in stock and column + b"/\x04" in stock
    assert column + struct.pack("<I", 1) + b"/\x04" not in stock
    assert b"map_42" not in stock and b"map_19" in stock and b"map_3" in stock
    assert b"\x05\x00DimId\0\0\0\0" in stock[b"portals"]
    assert_matching_records(stock, native, work.name)
    # Uniform Bedrock biome palettes have a one-bit header, 128 words, and a count.
    biome_id = 512 + 1 + 128 * 4 + 4
    assert struct.unpack_from("<I", stock[end_key + b"+"], biome_id) == (8,)
    assert struct.unpack_from("<I", stock[column + b"+"], biome_id) == (9,)
    print("Dimension targets, portal and map remapping, and biome aliases matched Chunker")

    # Conflicting writes cannot reproduce Chunker's scheduling-dependent result.
    merge = work / "merge"
    merge.mkdir()
    merge_world = merge / "source"
    create_world(merge_world, player=False)
    first = {"minecraft:overworld": "minecraft:overworld", "minecraft:the_nether": "minecraft:overworld"}
    config = merge_world / "dimension_mappings.chunker.json"
    config.write_text(json.dumps(first), encoding="utf-8")
    conflict = merge / "conflict"
    result = subprocess.run([args.native, "java-bedrock-world", merge_world, terrain, rules, conflict],
                            capture_output=True, check=False)
    assert result.returncode == 1 and b"overlapping columns with different Bedrock records" in result.stderr
    assert not conflict.exists()

    compatible = merge / "compatible"
    compatible.mkdir()
    overworld = merge_world / "region/r.0.0.mca"
    nether = merge_world / "DIM-1/region/r.0.0.mca"
    biome = sequence("palette", 8, nbt_string("minecraft:plains"))

    def section_at(y, block):
        palette = sequence("palette", 10, text("Name", block) + b"\0")
        return tag(1, "Y", bytes([y])) + compound("block_states", palette) + compound("biomes", biome) + b"\0"

    def column_at_origin(*sections):
        return compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                        text("Status", "minecraft:full"), sequence("sections", 10, *sections))

    base = section_at(4, "minecraft:stone")
    extra = section_at(5, "minecraft:netherrack")
    write_region(overworld, (0, column_at_origin(base)))
    write_region(nether, (0, column_at_origin(base, extra)))
    stock, native, _, _ = run_world_conversion(args, reference, compatible, merge_world, terrain, rules, "20.80",
                                                desktop_source="1.19.4", desktop_options={"dimensionMappings": first})
    assert b"minecraft:stone" in stock[column + b"/\x04"]
    assert b"minecraft:netherrack" in stock[column + b"/\x05"]
    assert_matching_records(stock, native, "compatible overlapping columns")
    print("Remapped dimensions shared identical records and preserved their distinct subchunks")

    palette = sequence("palette", 10, text("Name", "minecraft:netherrack") + b"\0")
    biome = sequence("palette", 8, nbt_string("minecraft:nether_wastes"))
    section = tag(1, "Y", b"\x04") + compound("block_states", palette) + compound("biomes", biome) + b"\0"
    column_nbt = compound("", integer("DataVersion", version), integer("xPos", 1), integer("zPos", 0),
                          text("Status", "minecraft:full"), sequence("sections", 10, section))
    write_region(merge_world / "DIM-1/region/r.0.0.mca", (1, column_nbt))
    stock, native, _, _ = run_world_conversion(args, reference, merge, merge_world, terrain, rules, "20.80")
    assert struct.pack("<ii", 1, 0) + b"/\x04" in stock
    assert_matching_records(stock, native, merge.name)
    print("Remapped dimensions merged disjoint columns in the same region")

    def bounds(min_x, max_x):
        return {"minChunkX": min_x, "maxChunkX": max_x, "minChunkZ": 0, "maxChunkZ": 0}

    pruning = {"configs": {
        "minecraft:overworld": {"include": False, "regions": [bounds(0, 0)]},
        "minecraft:the_nether": {"include": True, "regions": [bounds(1, 1)]}
    }}
    (merge_world / "pruning.chunker.json").write_text(json.dumps(pruning), encoding="utf-8")
    portals = merge_world / "DIM-1/poi"
    def portal_at(x):
        return portal_poi(version, [(px, y, 0) for y in range(64, 67) for px in (x, x + 1)])
    write_region(portals / "r.0.0.mca", (0, portal_at(3)), (1, portal_at(18)))
    write_region(portals / "r.-1.0.mca", (31, portal_at(-3)))
    pruned = work / "pruned"
    pruned.mkdir()
    stock, native, _, _ = run_world_conversion(args, reference, pruned, merge_world, terrain, rules, "20.80",
                                                desktop_source="1.19.4", desktop_options={
                                                    "dimensionMappings": first, "pruning": pruning
                                                })
    assert bytes(8) + b"/\x04" not in stock
    assert struct.pack("<ii", 1, 0) + b"/\x04" in stock
    assert stock[b"portals"].count(b"\x05\x00DimId") == 1
    assert b"\x03\x03\x00TpX" + struct.pack("<i", 18) in stock[b"portals"]
    assert_matching_records(stock, native, pruned.name)
    print("Include and exclude pruning applied to original dimensions and portal columns")

    numeric = work / "numeric"
    numeric_world = numeric / "source"
    create_numeric_world(numeric_world, 1241)
    (numeric_world / "dimension_mappings.chunker.json").write_text(json.dumps({
        "minecraft:overworld": "minecraft:the_nether"
    }), encoding="utf-8")
    (numeric_world / "biome_mappings.chunker.json").write_text(json.dumps({
        "minecraft:plains": "minecraft:extreme_hills"
    }), encoding="utf-8")
    terrain, rules = make_tables(reference, numeric, "1.12.1", 1241, 361)
    stock, native, _, _ = run_world_conversion(args, reference, numeric, numeric_world, terrain, rules, "12")
    assert bytes(8) + struct.pack("<I", 1) + b"-" in stock
    assert_matching_records(stock, native, numeric.name)
    print("Numeric Java biomes retained their source interpretation when remapped to an older target")




def compare_world_settings(args, reference, work):
    cases = (
        ("20.80", 671, {"GeneratorType": "VOID", "playerPermissionsLevel": 1}),
        ("17.30", 465, {"GeneratorType": "FLAT", "playerPermissionsLevel": 0, "CavesAndCliffs": False}),
    )
    for target, protocol, advanced in cases:
        case = work / target
        world = case / "source"
        create_world(world, player=False)
        settings = {"LevelName": "世界 🌍", "Difficulty": 3, "GameType": 3, "hardcore": True,
                    "maxCommandChainLength": 8000, "SpawnY": -1, "rainLevel": 0.125,
                    "RandomSeed": "98765432123456", "showcoordinates": True,
                    "Time": 1099511627776, "FlatWorldVersion": 0, "unknown": {"ignored": True}, **advanced}
        (world / "world_settings.chunker.json").write_text(json.dumps(settings), encoding="utf-8")
        terrain, rules = make_tables(reference, case, "1.19.4", 3337, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target,
                                                    desktop_source="1.19.4", desktop_options={"worldSettings": settings})
        assert_matching_records(stock, native, f"world settings for Bedrock 1.{target}")

        embedded = case / "embedded"
        subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, embedded], check=True)
        subprocess.run([*reference, "WorldReference", "compare-level", case / "expected/level.dat",
                        embedded / "level.dat"], check=True)
        subprocess.run([*reference, "WorldReference", "dump", embedded / "db", embedded / "records.bin"], check=True)
        assert_matching_records(stock, read_records(embedded / "records.bin"), f"saved world settings for Bedrock 1.{target}")
    print("World settings, permissions, generator and terrain matched Chunker through desktop and saved settings")


def compare_world_experiments(args, reference, work):
    cases = (
        ("r20-pack", "1.19.3", 3218, "19.80", 582, "update_1_20", {}, "next_major_update"),
        ("r20-disabled", "1.19.3", 3218, "19.80", 582, "update_1_20", {"R20Support": False}, None),
        ("r21-forced", "1.19.4", 3337, "20.60", 649, None, {"R21Support": True}, "armadillo"),
        ("summer", "1.21.7", 4438, "21.80", 800, None, {}, "y_2025_drop_2"),
        ("autumn", "1.21.8", 4440, "21.100", 827, None, {"AutumnDrop2025": True}, "y_2025_drop_3"),
        ("winter", "26.4", 5128, "26.60", 2223, None, {}, "y_2026_drop_4"),
        ("unsupported", "1.19.4", 3337, "20.80", 671, None, {"WinterDrop2026": True}, None),
    )
    for label, source, version, target, protocol, pack, overrides, flag in cases:
        case = work / label
        world = case / "source"
        create_world(world, player=False, version=version)
        if pack:
            level = compound("", compound("Data", integer("DataVersion", version),
                                          compound("Version", integer("Id", version)),
                                          compound("DataPacks", sequence("Enabled", 8, nbt_string(pack)))))
            (world / "level.dat").write_bytes(gzip.compress(level))
        if overrides:
            (world / "world_settings.chunker.json").write_text(json.dumps(overrides), encoding="utf-8")
        terrain, rules = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target,
                                                    desktop_source=source, desktop_options={"worldSettings": overrides})
        assert_matching_records(stock, native, label)
        level = (case / "expected/level.dat").read_bytes()
        assert (b"\x0b\x00experiments" in level) == (flag is not None), label
        if flag:
            assert flag.encode("ascii") in level, label
    print("World experiments from data packs, release defaults and user settings matched Chunker")


def compare_launcher(args, reference, work, launch=None):
    world = work / "source world"
    create_world(world, player=False)
    player = compound("Player", sequence("Inventory", 10, item(3337, "apple", 3, 0)))
    level = compound("", compound("Data", integer("DataVersion", 3337), compound("Version", integer("Id", 3337)), player))
    (world / "level.dat").write_bytes(gzip.compress(level))
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337)):
        make_packaged_profiles(reference, work / "profiles", source, version, (("1.12.0", 361), ("1.20.80", 671)))
    pack_profiles(args, work / "profiles")
    executable = work / "fast-chunk.exe"
    copyfile(args.native, executable)
    executable.chmod(0o755)
    command = [executable] if launch is None else launch(executable)
    # The explicit world and biome options replace these embedded files.
    (world / "world_settings.chunker.json").write_text("{ invalid", encoding="utf-8")
    (world / "biome_mappings.chunker.json").write_text("{ invalid", encoding="utf-8")
    dimensions = {"minecraft:overworld": "minecraft:the_end", "minecraft:the_nether": "minecraft:overworld"}
    (world / "dimension_mappings.chunker.json").write_text(json.dumps(dimensions), encoding="utf-8")
    biomes = work / "biome settings.json"
    biomes.write_text(json.dumps({"minecraft:plains": "minecraft:desert"}), encoding="utf-8")
    blocks = work / "block settings.json"
    blocks.write_text(json.dumps({
        "identifiers": [{"old_identifier": "minecraft:grass_block", "new_identifier": "minecraft:stone_stairs"}],
        "items": [{"old_identifier": "minecraft:apple", "new_identifier": "minecraft:golden_apple"}],
    }), encoding="utf-8")
    world_settings = json.dumps({"LevelName": "世界 🌍", "Difficulty": 3, "R20Support": True}, ensure_ascii=False)
    options = ["--inputDirectory", world, "--outputFormat=BEDROCK_1_20_80", "--worldSettings", world_settings,
               "-b", biomes, "--blockMappings", blocks, '-c={"enableCompact":false,"mapConversion":false}',
               '--pruning={"configs":{"minecraft:the_nether":{"include":true,"regions":[]}}}']
    stock, native = work / "expected", work / "native"
    # The Java 17 launcher may transcode Windows command-line arguments through
    # the system code page. Give the reference the same JSON as an ASCII string.
    reference_options = [json.dumps(json.loads(world_settings)) if option == world_settings else option
                         for option in options]
    subprocess.run([args.java, "-Xmx384M", "-jar", args.reference_jar, *reference_options, "-o", stock], check=True)
    subprocess.run([*command, *options, "-o", native], check=True)
    subprocess.run([*reference, "WorldReference", "compare-level", stock / "level.dat", native / "level.dat"], check=True)
    for result in (stock, native):
        subprocess.run([*reference, "WorldReference", "dump", result / "db", result / "records.bin"], check=True)
    baseline = read_records(stock / "records.bin")
    assert b"minecraft:stone_stairs" in baseline[bytes(8) + struct.pack("<I", 2) + b"/\x04"]
    assert bytes(8) + b"/\x04" in baseline
    assert b"minecraft:golden_apple" in baseline[b"~local_player"]
    assert_matching_records(baseline, read_records(native / "records.bin"), "launcher options")
    print("The launcher matched Chunker with inline JSON and file arguments")


def compare_block_remapping(args, reference, work):
    world = work / "source"
    create_world(world, player=False)
    mapping = {
        "types": {"orientation": [{"input": "west", "output": True}]},
        "state_lists": {"stairs": [{"old_state": "facing", "new_state": "lit", "type": "orientation"}]},
        "items": [{"old_identifier": "minecraft:apple", "new_identifier": "minecraft:golden_apple",
                   "new_state_values": {"data": 1}}],
        "identifiers": [
            {"old_identifier": "minecraft:apple", "new_identifier": "minecraft:stick"},
            {"old_identifier": "minecraft:stick", "new_identifier": "minecraft:apple"},
            {"old_identifier": "minecraft:stone", "new_identifier": "minecraft:diamond_block"},
            {"old_identifier": "minecraft:dirt", "new_identifier": "minecraft:diamond_block"},
            {"old_identifier": "minecraft:oak_stairs", "new_identifier": "example:unused"},
            {"old_identifier": "minecraft:oak_stairs", "old_state_values": {"facing": "east"},
             "new_identifier": "example:wet_without_states"},
            {"old_identifier": "minecraft:oak_stairs", "old_state_values": {"facing": "west"},
             "new_identifier": "example:custom_stairs", "new_state_values": {"age": 2, "style": "plain"},
             "state_list": "stairs"},
            {"old_identifier": "minecraft:oak_stairs", "old_state_values": {"facing": "west", "waterlogged": True},
             "new_identifier": "example:incorrect_boolean_match"},
            {"old_identifier": "example:unknown", "new_identifier": "minecraft:diamond_block"},
            {"old_identifier": "$custom_block", "new_identifier": "example:renamed",
             "state_list": "*"},
        ],
    }
    (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")

    def block(name, properties=None):
        data = text("Name", name)
        if properties:
            data += compound("Properties", *(text(key, value) for key, value in properties.items()))
        return data + b"\0"

    stairs = {"facing": "west", "half": "top", "shape": "straight"}
    palette = sequence("palette", 10, block("minecraft:stone"), block("minecraft:dirt"),
                       block("minecraft:oak_stairs", {**stairs, "waterlogged": "true"}),
                       block("minecraft:oak_stairs", {**stairs, "waterlogged": "false"}),
                       block("example:unknown"), block("example:raw", {"color": "amber"}),
                       block("minecraft:oak_stairs", {**stairs, "facing": "east", "waterlogged": "true"}))
    packed = tag(12, "data", struct.pack(">IQ", 256, 0x6543210) + bytes(8 * 255))
    biome = sequence("palette", 8, nbt_string("minecraft:plains"))
    section = tag(1, "Y", b"\x04") + compound("block_states", palette + packed) + compound("biomes", biome) + b"\0"
    chunk = compound("", integer("DataVersion", 3337), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section))
    write_region(world / "region/r.0.0.mca", (0, chunk))

    def set_player(items):
        player = compound("Player", sequence("Inventory", 10, *items))
        level = compound("", compound("Data", integer("DataVersion", 3337), compound("Version", integer("Id", 3337)),
                                      player))
        (world / "level.dat").write_bytes(gzip.compress(level))

    set_player([item(3337, "apple", 3, 0), item(3337, "stick", 2, 1)])
    terrain, rules = make_tables(reference, work, "1.19.4", 3337, 671)
    stock, native, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "20.80",
                                                desktop_source="1.19.4", desktop_options={"blockMappings": mapping})
    palette = stock[bytes(8) + b"/\x04"]
    assert palette[1] == 2, "The remapped stairs must retain their liquid layer"
    assert palette.count(b"minecraft:diamond_block") == 3, "Distinct Java blocks retain distinct palette entries"
    assert palette.count(b"example:custom_stairs") == 2
    assert b"example:renamed" in palette and b"amber" in palette
    assert b"example:incorrect_boolean_match" not in palette
    assert b"minecraft:golden_apple" in stock[b"~local_player"]
    assert b"minecraft:apple" in stock[b"~local_player"]
    assert b"minecraft:stick" not in stock[b"~local_player"]
    assert_matching_records(stock, native, "block mappings")

    disabled = work / "remapping-without-custom"
    disabled.mkdir()
    settings = world / "converter_settings.chunker.json"
    settings.write_text('{"customIdentifiers": false}', encoding="utf-8")
    disabled_stock, disabled_native, _, _ = run_world_conversion(
        args, reference, disabled, world, terrain, rules, "20.80", desktop_source="1.19.4",
        desktop_options={"blockMappings": mapping, "customIdentifiers": False})
    dry_palette = disabled_stock[bytes(8) + b"/\x04"]
    assert dry_palette[1] == 1 and b"example:custom_stairs" in dry_palette
    assert b"example:renamed" in dry_palette and b"amber" in dry_palette
    assert_matching_records(disabled_stock, disabled_native, "block mappings with custom identifiers disabled")
    settings.unlink()

    embedded = work / "embedded"
    subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, embedded], check=True)
    subprocess.run([*reference, "WorldReference", "dump", embedded / "db", embedded / "records.bin"], check=True)
    assert_matching_records(stock, read_records(embedded / "records.bin"), "embedded block mappings")
    for target, protocol in (("12", 361), ("18.30", 503), ("26.70", 2259)):
        extra = work / target
        extra.mkdir()
        extra_terrain, extra_rules = make_tables(reference, extra, "1.19.4", 3337, protocol)
        stock_extra, native_extra, _, _ = run_world_conversion(args, reference, extra, world,
            extra_terrain, extra_rules, target, desktop_source="1.19.4", desktop_options={"blockMappings": mapping})
        assert_matching_records(stock_extra, native_extra, f"Bedrock 1.{target} block mappings")

    inventory = work / "block-item"
    inventory.mkdir()
    set_player([item(3337, "dirt", 1, 0)])
    stock_item, native_item, _, _ = run_world_conversion(args, reference, inventory, world,
        terrain, rules, "20.80", desktop_source="1.19.4", desktop_options={"blockMappings": mapping})
    assert b"minecraft:diamond_block" in stock_item[b"~local_player"]
    assert_matching_records(stock_item, native_item, "mapped dirt inventory block")
    print("Typed block rules, waterlogging, palette order and simple item remaps matched Chunker")


def compare_custom_blocks(args, reference, work):
    cases = (("1.19.4", 3337, "12", 361), ("1.19.4", 3337, "20.80", 671), ("26.4", 5128, "26.70", 2259))
    for source, version, target, protocol in cases:
        case = work / f"{source}-to-{target}"
        world = case / "source"
        world.mkdir(parents=True)
        item_count = integer("count", 2) if version >= 3837 else tag(1, "Count", b"\x02")
        custom_item = text("id", "example:fixture") + integer("Damage", 12) + item_count + tag(1, "Slot", b"\x03") + b"\0"
        inventory = sequence("Inventory", 10, custom_item)
        if version >= 4786:
            player = tag(11, "singleplayer_uuid", struct.pack(">IIIII", 4, 0x2EC5AD91, 0xDBA94CDD, 0xA72772C2, 0xE362D91C))
            sidecar = world / "players/data/2ec5ad91-dba9-4cdd-a727-72c2e362d91c.dat"
            sidecar.parent.mkdir(parents=True)
            sidecar.write_bytes(gzip.compress(compound("", integer("DataVersion", version), compound("data", inventory))))
        else:
            player = compound("Player", inventory)
        level = compound("", compound("Data", integer("DataVersion", version),
                         compound("Version", integer("Id", version)), compound("WorldGenSettings"), player))
        (world / "level.dat").write_bytes(gzip.compress(level))

        def block(name, *properties):
            identifier = text("id" if version >= 5023 else "Name", name)
            if properties:
                identifier += compound("properties" if version >= 5023 else "Properties", *properties)
            return identifier + b"\0"

        typed = (text("Aa", "first"), integer("BB", 7), tag(1, "lamp", b"\1"),
                 text("label", 'état "frais"'))
        air = block("minecraft:air")
        palette = sequence("palette", 10, air,
                           block("example:fixture", *typed, text("waterlogged", "true")),
                           block("example:fixture", *typed, tag(1, "waterlogged", b"\1")),
                           block("example:fixture", *typed, integer("waterlogged", 1)),
                           block("example:fixture", *typed, text("waterlogged", "false")),
                           block("example:block_without_states"),
                           block("example:collision", *typed),
                           block("example:collision", *reversed(typed)))
        packed = tag(12, "data", struct.pack(">IQ", 256, 0x76543210) + bytes(8 * 255))
        biome = sequence("palette", 8, nbt_string("minecraft:plains"))
        section = tag(1, "Y", b"\x04") + compound("block_states", palette + packed) + compound("biomes", biome) + b"\0"
        chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                         text("Status", "minecraft:full"), sequence("sections", 10, section))
        dimension = world / "dimensions/minecraft/overworld" if version >= 4786 else world
        write_region(dimension / "region/r.0.0.mca", (0, chunk))
        terrain, rules = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target, desktop_source=source)
        block_palette = stock[bytes(8) + b"/\x04"]
        assert block_palette[1] == 2 and block_palette.count(b"example:fixture") == 2
        assert b"example:block_without_states" in block_palette
        assert b"\x03\x02\0BB\x07\0\0\0" in block_palette and b"\x01\x04\0lamp\1" in block_palette
        assert b"example:fixture" in stock[b"~local_player"]
        assert b"\x03\x04\0data\x0c\0\0\0" in stock[b"~local_player"]
        assert_matching_records(stock, native, f"{source} to {target} custom block states")

        disabled = case / "disabled"
        disabled.mkdir()
        (world / "converter_settings.chunker.json").write_text('{"customIdentifiers": false}', encoding="utf-8")
        stock, native, _, _ = run_world_conversion(
            args, reference, disabled, world, terrain, rules, target,
            desktop_source=source, desktop_options={"customIdentifiers": False})
        assert all(b"example:fixture" not in record for record in stock.values())
        assert_matching_records(stock, native, f"{source} to {target} custom identifiers disabled")

        if protocol == 671:
            remapped = case / "typed-remapping"
            remapped.mkdir()
            (world / "converter_settings.chunker.json").unlink()
            mappings = {"identifiers": [{"old_identifier": "example:fixture", "old_state_values": {"BB": 7, "lamp": True},
                                         "new_identifier": "minecraft:glass"},
                                        {"old_identifier": "example:collision", "new_identifier": "example:copied",
                                         "state_list": "*"}]}
            (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
            stock, native, _, _ = run_world_conversion(args, reference, remapped, world, terrain, rules, target,
                desktop_source=source, desktop_options={"blockMappings": mappings})
            block_palette = stock[bytes(8) + b"/\x04"]
            assert b"minecraft:glass" in block_palette and b"example:fixture" not in block_palette
            assert b"example:copied" in block_palette and b"example:collision" not in block_palette
            assert_matching_records(stock, native, "typed custom block remapping")
    print("Custom block and item states, waterlogging, disabling diagnostics and typed remapping matched Chunker")


def compare_vanilla_state_remapping(args, reference, work):
    world = work / "source"
    create_world(world, player=False)
    mapping = {"identifiers": [
        {"old_identifier": "minecraft:oak_stairs", "new_identifier": "minecraft:stone_stairs"},
        {"old_identifier": "minecraft:oak_stairs", "old_state_values": {"facing": "west"},
         "new_identifier": "minecraft:stone_stairs",
         "new_state_values": {"weirdo_direction": 2, "probe_9": True, "probe_51": 5}},
        {"old_identifier": "minecraft:dirt", "new_identifier": "minecraft:diamond_block",
         "new_state_values": {"probe_9": True, "probe_51": 5}},
        {"old_identifier": "minecraft:andesite", "new_identifier": "minecraft:future_example",
         "new_state_values": {"probe_9": True, "probe_51": 5}},
        {"old_identifier": "minecraft:oak_slab", "new_identifier": "minecraft:mangrove_slab"},
        {"old_identifier": "minecraft:spruce_log", "new_identifier": "minecraft:stripped_oak_log"},
    ]}
    (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")

    def block(name, properties):
        return text("Name", name) + compound("Properties", *(text(key, value) for key, value in properties.items())) + b"\0"

    stairs = {"half": "top", "shape": "straight", "waterlogged": "true"}
    palette = sequence("palette", 10,
        block("minecraft:oak_stairs", {**stairs, "facing": "east"}),
        block("minecraft:oak_stairs", {**stairs, "facing": "west"}),
        block("minecraft:oak_slab", {"type": "top", "waterlogged": "true"}),
        block("minecraft:oak_slab", {"type": "double", "waterlogged": "false"}),
        block("minecraft:spruce_log", {"axis": "z"}), block("minecraft:dirt", {}), block("minecraft:andesite", {}))
    packed = tag(12, "data", struct.pack(">IQ", 256, 0x6543210) + bytes(8 * 255))
    biome = sequence("palette", 8, nbt_string("minecraft:plains"))
    section = tag(1, "Y", b"\x04") + compound("block_states", palette + packed) + compound("biomes", biome) + b"\0"
    chunk = compound("", integer("DataVersion", 3337), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section))
    write_region(world / "region/r.0.0.mca", (0, chunk))

    for target, protocol in (("18.30", 503), ("20.80", 671), ("26.70", 2259)):
        case = work / target
        case.mkdir()
        terrain, rules = make_tables(reference, case, "1.19.4", 3337, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world,
            terrain, rules, target, desktop_source="1.19.4", desktop_options={"blockMappings": mapping})
        palette = stock[bytes(8) + b"/\x04"]
        assert palette[1] == 2, "Remapped vanilla blocks must retain the liquid layer"
        assert palette.count(b"minecraft:stone_stairs") == 2
        assert b"\x10\x00weirdo_direction\x02\x00\x00\x00" in palette
        assert b"probe_9" in palette and b"probe_51" in palette
        assert palette.count(b"minecraft:mangrove_slab") == 2
        assert b"minecraft:stripped_oak_log" in palette and b"minecraft:diamond_block" in palette
        assert b"pillar_axis\x01\x00z" in palette
        assert b"minecraft:future_example" in palette
        assert_matching_records(stock, native, f"Bedrock 1.{target} vanilla block states")
    print("Vanilla state remapping retained stairs, slabs, log axes and explicit overrides byte for byte")


def compare_colliding_state_remapping(args, reference, work):
    world = work / "source"
    create_world(world, player=False)
    mapping = {"identifiers": [
        {"old_identifier": "minecraft:stone", "new_identifier": "example:collision",
         "new_state_values": {"a1": "first", "_o": 7}},
        {"old_identifier": "minecraft:dirt", "new_identifier": "example:reversed",
         "new_state_values": {"_o": 7, "a1": "first", "waterlogged": True}},
        {"old_identifier": "minecraft:oak_slab", "new_identifier": "example:slab",
         "new_state_values": {"a1": "first", "_o": 7, "probe_9": True, "probe_51": 5}},
        {"old_identifier": "minecraft:oak_stairs", "new_identifier": "example:stairs",
         "new_state_values": {"a1": "first", "_o": 7, "waterlogged": False}},
        {"old_identifier": "minecraft:spruce_slab", "new_identifier": "example:wet_unchanged"},
        {"old_identifier": "minecraft:birch_slab", "new_identifier": "example:wet_single_state",
         "new_state_values": {"label": "preserved"}},
    ]}
    (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")

    def block(name, **properties):
        return text("Name", name) + compound("Properties", *(text(key, value) for key, value in properties.items())) + b"\0"

    palette = sequence("palette", 10, block("minecraft:air"), block("minecraft:stone"), block("minecraft:dirt"),
                       block("minecraft:oak_slab", type="top", waterlogged="true"),
                       block("minecraft:oak_slab", type="bottom", waterlogged="false"),
                       block("minecraft:oak_stairs", facing="east", half="top", shape="straight", waterlogged="true"),
                       block("minecraft:spruce_slab", type="top", waterlogged="true"),
                       block("minecraft:birch_slab", type="top", waterlogged="true"))
    packed = tag(12, "data", struct.pack(">IQ", 256, 0x76543210) + bytes(8 * 255))
    biome = sequence("palette", 8, nbt_string("minecraft:plains"))
    section = tag(1, "Y", b"\x04") + compound("block_states", palette + packed) + compound("biomes", biome) + b"\0"
    chunk = compound("", integer("DataVersion", 3337), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section))
    write_region(world / "region/r.0.0.mca", (0, chunk))

    for target, protocol in (("12", 361), ("20.80", 671), ("26.70", 2259)):
        case = work / target
        case.mkdir()
        terrain, rules = make_tables(reference, case, "1.19.4", 3337, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target,
                                                    desktop_source="1.19.4", desktop_options={"blockMappings": mapping})
        palette = stock[bytes(8) + b"/\x04"]
        assert palette[1] == 2, "Remapped wet blocks must retain the liquid layer"
        for name in (b"example:collision", b"example:reversed", b"example:slab", b"example:stairs",
                     b"example:wet_unchanged", b"example:wet_single_state"):
            assert name in palette, name
        assert_matching_records(stock, native, f"Bedrock 1.{target} colliding remapped states")
    print("Colliding custom block states retained their Bedrock byte order and liquid layers")


def compare_item_variant_remapping(args, reference, work):
    cases = (("1.19.4", 3337, "20.80", 671), ("1.20.5", 3837, "18.30", 503),
             ("1.20.5", 3837, "26.70", 2259))
    mapping = {"items": [
        {"old_identifier": "minecraft:potion", "new_identifier": "example:generic_potion"},
        {"old_identifier": "minecraft:potion", "old_state_values": {"data": 7},
         "new_identifier": "example:elixir", "new_state_values": {"data": 19}},
        {"old_identifier": "minecraft:red_dye", "new_identifier": "minecraft:dye", "new_state_values": {"data": 4}},
        {"old_identifier": "minecraft:dirt", "new_identifier": "example:soil"},
        {"old_identifier": "minecraft:skeleton_spawn_egg", "new_identifier": "example:egg"},
    ], "identifiers": [
        {"old_identifier": "minecraft:oak_slab", "new_identifier": "minecraft:mangrove_slab",
         "new_state_values": {"minecraft:vertical_half": "top"}},
        {"old_identifier": "minecraft:stone", "new_identifier": "minecraft:stone_slab",
         "new_state_values": {"stone_slab_type": "stone", "top_slot_bit": True}},
        {"old_identifier": "minecraft:oak_log", "new_identifier": "minecraft:stripped_spruce_log",
         "new_state_values": {"pillar_axis": "z"}},
        {"old_identifier": "minecraft:stick", "old_state_values": {"data": 3},
         "new_identifier": "example:rod", "state_list": "*"},
    ]}
    for source, version, target, protocol in cases:
        case = work / f"{source}-to-{target}"
        world = case / "source"
        create_world(world, player=False, version=version)
        slots = [
            item(version, "potion", 1, 0, potion="minecraft:long_night_vision")[:-1] + integer("Damage", 7) + b"\0",
            item(version, "red_dye", 4, 1),
            item(version, "dirt", 3, 2),
            item(version, "skeleton_spawn_egg", 1, 3),
            item(version, "stick", 5, 4)[:-1] + tag(2, "Damage", struct.pack(">h", 3)) + b"\0",
            item(version, "oak_slab", 6, 5),
            item(version, "oak_log", 7, 6),
            item(version, "stone", 1, 8),
            item(version, "potion", 1, 7, potion="minecraft:water")[:-1] + integer("Damage", 3) + b"\0",
        ]
        player = compound("Player", sequence("Inventory", 10, *slots))
        level = compound("", compound("Data", integer("DataVersion", version), compound("Version", integer("Id", version)),
                                      player))
        (world / "level.dat").write_bytes(gzip.compress(level))
        (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")
        terrain, rules = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target,
                                                    desktop_source=source, desktop_options={"blockMappings": mapping})
        inventory = stock[b"~local_player"]
        assert b"example:generic_potion\x02\x06\x00Damage\x00\x00" in inventory
        for name in (b"example:elixir", b"minecraft:dye", b"example:soil", b"example:egg", b"example:rod"):
            assert name in inventory, (source, name)
        assert b"example:elixir\x02\x06\x00Damage\x13\x00" in inventory
        assert b"example:rod\x02\x06\x00Damage\x03\x00" in inventory
        assert b"minecraft:mangrove_slab" in inventory and b"minecraft:vertical_half\x03\x00top" in inventory
        assert b"minecraft:stripped_spruce_log" in inventory and b"pillar_axis\x01\x00z" in inventory
        assert b"minecraft:double_stone_slab" in inventory
        assert_matching_records(stock, native, f"{source} to {target} item remapping")
    print("Damage selectors, potion variants, item aliases, namespaced targets and block-to-item rules and inventory block states matched Chunker")


def compare_typed_inventory_remapping(args, reference, work):
    bed = {"direction": 2, "head_piece_bit": True, "occupied_bit": True}
    skull = {"facing_direction": 3, "no_drop_bit": False}
    targets = [
        ("dirt", "minecraft:bed", bed),
        ("coal", "minecraft:bed", {**bed, "occupied_bit": False}),
        ("stick", "minecraft:skull", skull),
        ("apple", "minecraft:skull", {**skull, "data": 4}),
        ("stone", "minecraft:skull", {**skull, "no_drop_bit": True}),
        ("carrot", "example:carrot", {"some_state": "ignored"}),
    ]
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        if version < 1519:
            create_numeric_world(world, version)
            targets_for_source = targets + [("comparator", "minecraft:bed", {}),
                                            ("repeater", "minecraft:bed", bed)]
        else:
            create_world(world, player=False, version=version)
            targets_for_source = targets
        mapping = {"items": [{"old_identifier": "minecraft:" + name, "new_identifier": target,
                              "new_state_values": states} for name, target, states in targets_for_source]}
        slots = [item(version, name, 1, slot) for slot, (name, _, _) in enumerate(targets_for_source)]
        if version < 1519:
            for name, data in (("coal", 24), ("fish", -1)):
                mapping["items"].insert(0, {"old_identifier": "minecraft:" + name, "old_state_values": {"data": data},
                                            "new_identifier": "example:legacy_" + name})
                slots.append(item(version, name, 1, len(slots))[:-1] + tag(2, "Damage", struct.pack(">h", data)) + b"\0")
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *slots))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")
        for release, protocol in (("12", 361), ("21.30", 729), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release,
                                                       desktop_source=source, desktop_options={"blockMappings": mapping})
            assert_matching_records(stock, native, f"Java {source} typed inventory remapping to Bedrock 1.{release}")
            inventory = stock[b"~local_player"]
            for name, damage in (("minecraft:bed", 14), ("minecraft:bed", 9),
                                 ("minecraft:skull", 3 if protocol < 748 else 0), ("minecraft:skull", 4),
                                 ("example:carrot", 0)):
                assert name.encode() + b"\x02\x06\0Damage" + struct.pack("<h", damage) in inventory, (name, damage)
            if version < 1519:
                assert b"example:legacy_coal" in inventory and b"example:legacy_fish" in inventory
            print(f"Java {source} typed inventory remapping matched Bedrock 1.{release} records and diagnostics")


def compare_nested_items(args, reference, work):
    cases = (("1.12.2", 1343, "12", 361), ("1.19.4", 3337, "26.70", 2259),
             ("1.21.2", 4080, "26.70", 2259))
    for source, version, target, protocol in cases:
        case = work / source
        world = case / "source"
        if version < 1519:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837

        def stack(name, count=1, slot=None, properties=b""):
            return item(version, name, count, slot)[:-1] + (
                compound("components" if components else "tag", properties) if properties else b"") + b"\0"

        def bundle(name, entries, slot=None):
            return stack(name, slot=slot, properties=sequence(
                "minecraft:bundle_contents" if components else "Items", 10, *entries))

        def container(entries, slot, name="purple_shulker_box"):
            if components:
                slots = [integer("slot", index) + compound("item", child[:-1]) + b"\0" for index, child in entries]
                properties = (sequence("minecraft:container", 10, *slots) +
                              text("minecraft:custom_name", '{"text":"Supplies","color":"gold"}') +
                              compound("minecraft:container_loot", text("loot_table", "minecraft:chests/buried_treasure")))
            else:
                slots = [child[:-1] + tag(1, "Slot", bytes([index])) + b"\0" for index, child in entries]
                properties = compound("BlockEntityTag", sequence("Items", 10, *slots),
                                      text("CustomName", '{"text":"Supplies","color":"gold"}' if version >= 1519 else "Supplies"),
                                      text("LootTable", "minecraft:chests/buried_treasure"))
            return stack(name, slot=slot, properties=properties)

        contents = [(10, stack("coal", 4)), (2, stack("apple", 3)), (4, stack("air"))]
        inventory = [container(contents, 0), container([], 1), container([(4, stack("gold_ingot"))], 4, "hopper"),
                     container([(5, stack("iron_ingot"))], 5, "trapped_chest")]
        if version >= 1519:
            name = "red_bundle" if components else "bundle"
            nested = bundle("bundle", [stack("stick", 2)])
            inventory.extend((bundle(name, [stack("air"), stack("apple"), nested], 2), bundle(name, [], 3),
                              container([(5, bundle("bundle", [stack("emerald")]))], 6, "barrel")))
        if components:
            inventory.append(stack("ominous_bottle", slot=7,
                                   properties=integer("minecraft:ominous_bottle_amplifier", 4)))
            inventory.append(stack("golden_apple", slot=8, properties=
                                   compound("minecraft:food", integer("nutrition", 4),
                                            tag(5, "saturation", struct.pack(">f", 9.6))) +
                                   compound("minecraft:consumable") + integer("minecraft:max_stack_size", 16) +
                                   compound("fast_chunk:metadata", text("name", "Ignored component"))))
        player = compound("Player", sequence("Inventory", 10, *inventory))
        level_file = world / "level.dat"
        level = gzip.decompress(level_file.read_bytes())
        level_file.write_bytes(gzip.compress(level[:-2] + player + level[-2:]))
        tables = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, target,
                                                    desktop_source=source)
        output = stock[b"~local_player"]
        assert b"minecraft:apple" in output and b"minecraft:coal" in output
        assert b"loot_tables/chests/buriedtreasure.json" in output
        assert b"Supplies" in output
        if version >= 1519:
            assert output.count(b"storage_item_component_content") == 4 and b"minecraft:stick" in output
            assert b"minecraft:emerald" in output
        if components:
            assert b"minecraft:ominous_bottle\x02\x06\x00Damage\x04\0" in output
            assert b"minecraft:golden_apple" in output
        assert_matching_records(stock, native, f"{source} to {target} nested inventories")
    print("Inventory-bearing blocks, nested bundles and empty inventories matched Chunker")


def compare_spawn_egg_overrides(args, reference, work):
    numeric = work / "numeric"
    world = numeric / "source"
    create_numeric_world(world, 0)
    egg = (item(0, "spawn_egg", 1, 0)[:-1] + tag(2, "Damage", struct.pack(">h", 90))
           + compound("tag", compound("EntityTag", text("id", "minecraft:skeleton"))) + b"\0")
    metadata = world / "level.dat"
    level = gzip.decompress(metadata.read_bytes())
    player = compound("Player", sequence("Inventory", 10, egg))
    metadata.write_bytes(gzip.compress(level[:-2] + player + level[-2:]))
    terrain, rules = make_tables(reference, numeric, "1.8.8", 0, 671)
    stock, native, _, _ = run_world_conversion(args, reference, numeric, world, terrain, rules, "20.80", "1.8.8")
    assert_matching_records(stock, native, "numeric Java spawn egg metadata")
    assert b"minecraft:pig_spawn_egg" in stock[b"~local_player"]
    assert b"minecraft:skeleton_spawn_egg" not in stock[b"~local_player"]

    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        if version < 1519:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        egg = "spawn_egg" if version < 1519 else "cow_spawn_egg"
        entities = ("minecraft:pig", "minecraft:skeleton", "minecraft:fast_chunk_unknown",
                    "example:mount", "minecraft:creaking", "Pig", "pig", None)
        entries = []
        for slot, entity in enumerate(entities):
            payload = compound("minecraft:entity_data" if components else "EntityTag",
                               text("id", entity) if entity else b"")
            if slot in (0, 3):
                name = '{"text":"Farm egg"}'
                payload += text("minecraft:custom_name", name) if components else compound("display", text("Name", name))
            if slot == 4 and components:
                payload += integer("minecraft:repair_cost", 3)
            entries.append(item(version, egg, slot + 1, slot)[:-1]
                           + compound("components" if components else "tag", payload) + b"\0")
        for slot, name, entity in ((9, "apple", "minecraft:pig"), (10, "painting", "minecraft:painting"),
                                   (11, "spawn_egg", "minecraft:pig")):
            payload = compound("minecraft:entity_data" if components else "EntityTag", text("id", entity))
            entries.append(item(version, name, 1, slot)[:-1]
                           + compound("components" if components else "tag", payload) + b"\0")
        metadata = world / "level.dat"
        level = gzip.decompress(metadata.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *entries))
        metadata.write_bytes(gzip.compress(level[:-2] + player + level[-2:]))
        for target, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + target)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target, source)
            assert_matching_records(stock, native, f"Java {source} spawn egg overrides")
            inventory = stock[b"~local_player"]
            assert b"example:mount" in inventory and b"Farm egg" in inventory
            assert b"minecraft:fast_chunk_unknown" not in inventory
            if protocol == 2259:
                assert b"minecraft:pig_spawn_egg" in inventory and b"minecraft:skeleton_spawn_egg" in inventory
            print(f"Java {source} spawn egg overrides matched Bedrock 1.{target} records and diagnostics")
            if components and protocol == 2259:
                options = {"customIdentifiers": False}
                (world / "converter_settings.chunker.json").write_text(json.dumps(options), encoding="utf-8")
                disabled = work / "without-custom-entities"
                disabled.mkdir()
                stock, native, _, _ = run_world_conversion(args, reference, disabled, world, terrain, rules,
                                                           target, source, desktop_options=options)
                assert_matching_records(stock, native, "spawn egg overrides with custom identifiers disabled")
                assert b"example:mount" not in stock[b"~local_player"]
                (world / "converter_settings.chunker.json").unlink()
                mappings = {"items": [{"old_identifier": "minecraft:cow_spawn_egg",
                                       "new_identifier": "example:reward"}]}
                (world / "block_mappings.chunker.json").write_text(json.dumps(mappings), encoding="utf-8")
                remapped = work / "remapped-entities"
                remapped.mkdir()
                stock, native, _, _ = run_world_conversion(args, reference, remapped, world, terrain, rules, target,
                                                           source, desktop_options={"blockMappings": mappings})
                assert_matching_records(stock, native, "spawn egg overrides with an explicit item remap")
                assert b"example:reward" in stock[b"~local_player"]


def compare_player_head_items(args, reference, work):
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        if version < 1519:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        head = "skull" if version < 1519 else "player_head"
        # In Java's item data, older SkullOwner tags are distinct from a saved skull block entity.
        if components:
            profiles = (
                compound("minecraft:profile", text("name", "Profile name")),
                compound("minecraft:profile", sequence("properties", 10, text("value", "Texture data") + b"\0")),
                compound("minecraft:profile", sequence("properties", 10, text("signature", "Signature only") + b"\0")),
                compound("minecraft:block_entity_data", text("id", "minecraft:skull"),
                         compound("profile", text("name", "Tile owner"))),
                compound("minecraft:profile") + text("minecraft:note_block_sound", "minecraft:entity.cat.ambient"),
            )
        else:
            profiles = (
                text("SkullOwner", "Name shortcut"),
                compound("SkullOwner", text("Name", "Profile name")),
                compound("BlockEntityTag", text("id", "minecraft:skull"),
                         compound("Owner", text("Name", "Tile owner")), tag(1, "SkullType", b"\x03")),
                compound("BlockEntityTag") + tag(1, "Unbreakable", b"\x01"),
            )
        entries = []
        for slot, profile in enumerate(profiles):
            entry = item(version, head, 1, slot)[:-1]
            if version < 1519:
                entry += tag(2, "Damage", struct.pack(">h", 3))
            entries.append(entry + compound("components" if components else "tag", profile) + b"\0")
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *entries))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory head profiles to Bedrock 1.{release}")
            inventory = stock[b"~local_player"]
            assert b"Profile name" not in inventory and b"Texture data" not in inventory
            assert inventory.count(b"SkullType") == (3 if components else 2)
            print(f"Java {source} inventory heads matched Bedrock 1.{release} records and diagnostics")


def compare_campfire_items(args, reference, work):
    for source, version in (("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        create_world(world, player=False, version=version)
        components = version >= 3837
        entries = [item(version, "beef", 1, 2), item(version, "porkchop", 1, 1)]
        tile = compound("minecraft:block_entity_data" if components else "BlockEntityTag",
                        text("id", "minecraft:campfire"), sequence("Items", 10, *entries),
                        tag(11, "CookingTimes", struct.pack(">Iiiii", 4, 17, 81, 142, 0)))
        properties = tile
        if components:
            properties += sequence("minecraft:container", 10,
                                   integer("slot", 2) + compound("item", item(version, "salmon", 1)[:-1]) + b"\0",
                                   integer("slot", 4) + compound("item", item(version, "cod", 1)[:-1]) + b"\0")
        group = "components" if components else "tag"
        campfire = item(version, "campfire", 1, 0)[:-1] + compound(group, properties) + b"\0"
        soul = item(version, "soul_campfire", 1, 1)[:-1] + compound(group, tile) + b"\0"
        empty = item(version, "campfire", 1, 2)
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, campfire, soul, empty))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            compress_level_rules(rules)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory campfires to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"ItemTime3" + struct.pack("<i", 142) in output
            assert output.count(b"ItemTime1") == 2
            assert (b"minecraft:salmon" in output) == components
            assert b"minecraft:cod" not in output
            print(f"Java {source} inventory campfires matched Bedrock 1.{release} records and diagnostics")


def compare_lectern_and_jukebox_items(args, reference, work):
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        if version < 1519:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"

        def loaded(name, slot, *data):
            return (item(version, name, 1, slot)[:-1]
                    + compound(group, compound(block_data, text("id", "minecraft:" + name), *data)) + b"\0")

        record = item(version, "music_disc_cat" if version >= 1519 else "record_cat", 1)
        inventory = [loaded("jukebox", 0, compound("RecordItem", record[:-1])), loaded("jukebox", 1),
                     item(version, "jukebox", 1, 2)]
        if version >= 1519:
            book = example_book(version, False)
            inventory.extend((loaded("lectern", 3, integer("Page", 5), compound("Book", book[:-1])),
                              loaded("lectern", 4, integer("Page", -5)), item(version, "lectern", 1, 5)))
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *inventory))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            compress_level_rules(rules)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory lecterns and jukeboxes to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"RecordItem" in output
            if version >= 1519:
                assert b"totalPages" + struct.pack("<i", 2) in output
                assert b"page" + struct.pack("<i", -2) in output
            print(f"Java {source} inventory lecterns and jukeboxes matched Bedrock 1.{release} records and diagnostics")


def compare_spawner_items(args, reference, work):
    for source, version in (("1.8.8", 0), ("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        legacy = version < 1519
        if legacy:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"
        name = "mob_spawner" if legacy else "spawner"

        def loaded(slot, *data):
            return (item(version, name, 1, slot)[:-1]
                    + compound(group, compound(block_data, text("id", "MobSpawner" if legacy else "minecraft:mob_spawner"),
                                               *data)) + b"\0")

        entity_id = ("Pig" if version == 0 else "minecraft:pig") if legacy else "minecraft:zombified_piglin"
        entity = text("id", entity_id)
        unknown = text("id", "custom:unknown")
        if not legacy:
            entity = compound("entity", entity)
            unknown = compound("entity", unknown)
        inventory = (
            loaded(0, tag(2, "Delay", struct.pack(">h", 37)), compound("SpawnData", entity)),
            loaded(1, compound("SpawnData", unknown)),
            loaded(2),
            item(version, name, 1, 3),
        )
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *inventory))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            compress_level_rules(rules)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory spawners to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"Delay" + struct.pack("<h", 37) in output
            assert (b"minecraft:pig" if legacy else b"minecraft:zombie_pigman") in output
            print(f"Java {source} inventory spawners matched Bedrock 1.{release} records and diagnostics")


def compare_sign_items(args, reference, work):
    for source, version in (("1.19.4", 3337), ("1.21.8", 4440)):
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            world = case / "source"
            create_world(world, player=False, version=version)
            components = version >= 3837
            group = "components" if components else "tag"
            block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"

            def loaded(name, slot, *data):
                block_id = "hanging_sign" if name.endswith("_hanging_sign") else "sign"
                return (item(version, name, 1, slot)[:-1]
                        + compound(group, compound(block_data, text("id", "minecraft:" + block_id), *data)) + b"\0")

            inventory = [loaded("oak_sign", 0, *sign_fields(version)), loaded("oak_sign", 1),
                         item(version, "oak_sign", 1, 2)]
            if components and protocol == 2259:
                inventory.append(loaded("oak_hanging_sign", 3, *sign_fields(version)))
            level = world / "level.dat"
            metadata = gzip.decompress(level.read_bytes())
            player = compound("Player", sequence("Inventory", 10, *inventory))
            level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
            terrain, rules = make_tables(reference, case, source, version, protocol)
            compress_level_rules(rules)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory signs to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"Bonjour" in output and b"SignTextColor" in output
            if components and protocol == 2259:
                assert output.count(b"FrontText") == 3 and output.count(b"BackText") == 3
            print(f"Java {source} inventory signs matched Bedrock 1.{release} records and diagnostics")


def compare_beehive_items(args, reference, work):
    for source, version in (("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"
        bees_key = "minecraft:bees" if components else "Bees"
        bee = compound("entity_data" if components else "EntityData", text("id", "minecraft:bee")) + b"\0"
        bees = sequence(bees_key, 10, bee)
        inventory = []
        for slot, name in enumerate(("beehive", "bee_nest")):
            data = [text("id", "minecraft:beehive"), integer("x", -13 * slot), integer("z", 24 * slot)]
            if not components:
                data.append(bees)
            properties = [compound(block_data, *data)]
            if components:
                properties.append(bees)
            inventory.append(item(version, name, 1, slot)[:-1] + compound(group, *properties) + b"\0")
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *inventory))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("13", 388), ("14", 11400), ("14.20", 11420), ("14.30", 389),
                                  ("16", 407), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            compress_level_rules(rules)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory beehives to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            if release in ("16", "26.70"):
                assert b"minecraft:bee_nest" in output and output.count(b"\x03\0tag\0") == 2
                assert b"entity_data" not in output and b"EntityData" not in output
            elif release in ("12", "13"):
                assert b"minecraft:bee_nest" not in output
            else:
                assert b"minecraft:bee_nest" in output and b"\x03\0tag\0" not in output
            print(f"Java {source} inventory beehives matched Bedrock 1.{release} records and diagnostics")


def compare_command_and_beacon_items(args, reference, work):
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        legacy = version < 1519
        if legacy:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"

        def loaded(name, slot, block_id, *data):
            return (item(version, name, 1, slot)[:-1]
                    + compound(group, compound(block_data, text("id", block_id), *data)) + b"\0")

        command_id = "Control" if legacy else "minecraft:command_block"
        beacon_id = "Beacon" if legacy else "minecraft:beacon"
        label = (compound("CustomName", text("text", "Signal"), tag(1, "bold", b"\1")) if components
                 else text("CustomName", '{"text":"Signal","bold":true}'))
        effects = ((text("primary_effect", "haste"), text("secondary_effect", "example:unknown")) if components
                   else (integer("Primary", 3), integer("Secondary", 199)))
        unsupported = (text("primary_effect", "minecraft:darkness") if components else integer("Primary", 26))
        inventories = [
            loaded("command_block", 0, command_id, label,
                   tag(8, "Command", modified_utf8_string("say Bonjour 😀")),
                   tag(1, "auto", b"\1"), tag(1, "TrackOutput", b"\0")),
            loaded("chain_command_block", 1, command_id),
            item(version, "repeating_command_block", 1, 2),
            loaded("beacon", 3, beacon_id, label, *effects),
            loaded("beacon", 4, beacon_id, unsupported),
            item(version, "beacon", 1, 5),
        ]
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *inventories))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory commands and beacons to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"say Bonjour " + "😀".encode() in output and output.count(b"Signal") == 2
            assert b"primary" + struct.pack("<i", 3) in output
            print(f"Java {source} inventory commands and beacons matched Bedrock 1.{release} records and diagnostics")


def compare_processing_container_items(args, reference, work):
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        legacy = version < 1519
        if legacy:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"

        def loaded(name, slot, block_id, stacks, *data):
            tile = compound(block_data, text("id", block_id), *data,
                            sequence("Items", 10, *(item(version, stack, count, index) for index, stack, count in stacks)))
            properties = [tile]
            if components:
                # The component replaces the corresponding slot in the block entity.
                replacement = integer("slot", 0) + compound("item", item(version, "charcoal", 4)[:-1]) + b"\0"
                properties.extend((sequence("minecraft:container", 10, replacement),
                                   text("minecraft:custom_name", '{"text":"Supplies","color":"gold"}')))
            return item(version, name, 1, slot)[:-1] + compound(group, *properties) + b"\0"

        furnace_id = "Furnace" if legacy else "minecraft:furnace"
        brewing_id = "Cauldron" if legacy else "minecraft:brewing_stand"
        furnace_fields = ((integer("lit_time_remaining", 17), integer("cooking_time_spent", 37), integer("lit_total_time", 200))
                          if components else (tag(2, "BurnTime", struct.pack(">h", 13)),
                                              tag(2, "CookTime", struct.pack(">h", 37)),
                                              tag(2, "CookTimeTotal", struct.pack(">h", 200))))
        furnace_stacks = [(0, "iron_ore", 3), (2, "iron_ingot", 1)]
        inventory = [
            loaded("furnace", 0, furnace_id, furnace_stacks, *furnace_fields),
            loaded("brewing_stand", 1, brewing_id, [(0, "glass_bottle", 1), (3, "nether_wart", 1), (4, "blaze_powder", 2)],
                   tag(2, "BrewTime", struct.pack(">h", 92)), tag(1, "Fuel", b"\x11")),
            item(version, "furnace", 1, 2),
        ]
        if not legacy:
            for slot, name in enumerate(("blast_furnace", "smoker"), 3):
                inventory.append(loaded(name, slot, "minecraft:" + name, furnace_stacks, *furnace_fields))
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *inventory))
        level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory processing containers to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"CookTime" + struct.pack("<h", 37) in output
            assert b"BurnTime" + struct.pack("<h", 13 if legacy else 17 if components else 0) in output
            assert b"FuelAmount" + struct.pack("<h", 17) in output
            assert b"minecraft:nether_wart" in output and b"minecraft:iron_ingot" in output
            if components:
                charcoal = b"minecraft:coal\x02\x06\0Damage\x01\0" if protocol == 361 else b"minecraft:charcoal"
                assert b"Supplies" in output and charcoal in output
            print(f"Java {source} inventory processing containers matched Bedrock 1.{release} records and diagnostics")


def compare_ignored_inventory_metadata(args, reference, work):
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        if version < 1519:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        name = "water_bucket" if version < 1519 else "cod_bucket"
        metadata = (
            (compound("minecraft:bucket_entity_data", integer("Age", -13), text("Variant", "example:metadata")),
             compound("minecraft:jukebox_playable", text("song", "example:metadata")))
            if components else (compound("BucketVariantTag", integer("Variant", 19)),
                               integer("Age", -13), compound("PublicBukkitValues", text("example:metadata", "value")))
        )
        if version < 1519:
            sharpness = tag(2, "id", struct.pack(">h", 16)) + tag(2, "lvl", struct.pack(">h", 3)) + b"\0"
            sword = item(version, "diamond_sword", 1, 1)[:-1] + compound(
                "tag", integer("RepairCost", 7), sequence("Enchantments", 10, sharpness)) + b"\0"
        else:
            sword = item(version, "diamond_sword", 1, 1, repair=7, enchantments=[("minecraft:sharpness", 3)])
        inventory = [
            item(version, name, 1, 0)[:-1] + compound(group, *metadata) + b"\0",
            sword,
            item(version, "pale_oak_sign" if components else name, 2, 2)[:-1]
            + compound(group, *metadata) + b"\0",
            item(version, "iron_ingot", 0, 3),
            item(version, "gold_ingot", -7 if components else 249, 4),
            item(version, "diamond", 258 if components else 127, 5),
        ]
        level = world / "level.dat"
        level_nbt = gzip.decompress(level.read_bytes())
        player = compound("Player", sequence("Inventory", 10, *inventory))
        level.write_bytes(gzip.compress(level_nbt[:-2] + player + level_nbt[-2:]))
        for release, protocol in (("12", 361), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source)
            assert_matching_records(stock, native, f"Java {source} inventory metadata to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"RepairCost" + struct.pack("<i", 7) in output and b"ench" in output
            assert b"BucketVariantTag" not in output and b"example:metadata" not in output
            assert all(b"minecraft:" + name in output for name in (b"iron_ingot", b"gold_ingot", b"diamond"))
            print(f"Java {source} bucket and plug-in metadata matched Bedrock 1.{release} records and diagnostics")


def compare_builder_block_items(args, reference, work):
    for source, version in (("1.12.2", 1343), ("1.19.4", 3337), ("1.21.8", 4440)):
        world = work / source
        legacy = version < 1519
        if legacy:
            create_numeric_world(world, version)
        else:
            create_world(world, player=False, version=version)
        components = version >= 3837
        group = "components" if components else "tag"
        block_data = "minecraft:block_entity_data" if components else "BlockEntityTag"

        def loaded(name, slot, block_id, *data, repair=None):
            properties = [compound(block_data, text("id", block_id), *data)]
            if repair is not None:
                properties.append(integer("minecraft:repair_cost" if components else "RepairCost", repair))
            return item(version, name, 1, slot)[:-1] + compound(group, *properties) + b"\0"

        inventory = [
            loaded("structure_block", 0, "Structure" if legacy else "minecraft:structure_block",
                   text("name", "example:layout"), text("mode", "LOAD"), integer("posX", -4), integer("sizeY", 9),
                   text("rotation", "CLOCKWISE_90"), text("mirror", "FRONT_BACK")),
            loaded("comparator", 1, "Comparator" if legacy else "minecraft:comparator",
                   integer("OutputSignal", 11)),
            loaded("ender_chest", 2, "EnderChest" if legacy else "minecraft:ender_chest",
                   sequence("Items", 10, item(version, "apple", 2, 1))),
            item(version, "structure_block", 1, 3),
            loaded("enchanting_table", 6, "EnchantTable" if legacy else "minecraft:enchanting_table",
                   text("CustomName", "Rune Table" if legacy else '{"text":"Rune Table"}')),
            loaded("daylight_detector", 7, "DLDetector" if legacy else "minecraft:daylight_detector"),
        ]
        if not legacy:
            inventory.extend((loaded("bell", 8, "minecraft:bell"),
                              loaded("conduit", 9, "minecraft:conduit"),
                              loaded("sculk_sensor", 10, "minecraft:sculk_sensor",
                                     integer("last_vibration_frequency", 12), integer("x", -3)),
                              loaded("sculk_shrieker", 11, "minecraft:sculk_shrieker", repair=7),
                              loaded("sculk_catalyst", 12, "minecraft:sculk_catalyst")))
            inventory.append(loaded("jigsaw", 4, "minecraft:jigsaw",
                                    text("pool", "example:pool"), text("joint", "aligned"),
                                    integer("selection_priority", 7), integer("placement_priority", 19)))
        if components:
            inventory.extend((loaded("calibrated_sculk_sensor", 13, "minecraft:calibrated_sculk_sensor",
                                     integer("z", 24)),
                              loaded("trial_spawner", 15, "minecraft:trial_spawner", integer("next_mob_spawns_at", 42)),
                              loaded("vault", 16, "minecraft:vault", integer("x", 6)),
                              loaded("creaking_heart", 17, "minecraft:creaking_heart", integer("z", -9))))
        level = world / "level.dat"
        metadata = gzip.decompress(level.read_bytes())
        for release, protocol in (("12", 361), ("20.80", 671), ("26.70", 2259)):
            supported_inventory = list(inventory)
            if components:
                supported_inventory.append(loaded("crafter", 5, "minecraft:crafter",
                    sequence("Items", 10, item(version, "oak_planks", 2, 8)),
                    tag(11, "disabled_slots", struct.pack(">Iii", 2, 0, 3)),
                    integer("crafting_ticks_remaining", 6), repair=7))
                nested = integer("slot", 3) + compound("item", item(version, "diamond", 2)[:-1]) + b"\0"
                supported_inventory.append(item(version, "crafter", 2, 14)[:-1] +
                                           compound(group, sequence("minecraft:container", 10, nested)) + b"\0")
            player = compound("Player", sequence("Inventory", 10, *supported_inventory))
            level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release, source,
                                                        normalize_warning=normalize_item_block_entity_warning)
            assert_matching_records(stock, native, f"Java {source} inventory builder blocks to Bedrock 1.{release}")
            output = stock[b"~local_player"]
            assert b"example:layout" in output and b"OutputSignal" + struct.pack("<i", 11) in output
            assert b"minecraft:apple" in output and b"Rune Table" in output
            if not legacy:
                assert b"example:pool" in output
            if protocol == 361:
                assert b"minecraft:sculk_sensor" not in output
                assert b"minecraft:crafter" not in output and b"minecraft:diamond" not in output
                assert b"minecraft:vault" not in output and b"minecraft:creaking_heart" not in output
            elif not legacy:
                assert b"VibrationListener" in output
            if components and protocol != 361:
                assert b"disabled_slots" + struct.pack("<h", 9) in output
                assert b"minecraft:diamond" in output
                assert b"placement_priority" + struct.pack("<i", 19) in output
            print(f"Java {source} inventory builder blocks matched Bedrock 1.{release} records and diagnostics")


def compare_shelf_items(args, reference, work):
    source, version = "26.4", 5128
    world = work / "source"
    create_world(world, player=False, version=version)
    uuid = (0x2EC5AD91, 0xDBA94CDD, 0xA72772C2, 0xE362D91C)
    level = world / "level.dat"
    metadata = gzip.decompress(level.read_bytes())
    level.write_bytes(gzip.compress(metadata[:-2] + tag(11, "singleplayer_uuid",
                                                        struct.pack(">IIIII", 4, *uuid)) + metadata[-2:]))
    player = world / "players/data/2ec5ad91-dba9-4cdd-a727-72c2e362d91c.dat"
    player.parent.mkdir(parents=True)

    def shelf(name, slot, entries):
        contents = [integer("slot", index) + compound("item", item(version, child, 1)[:-1]) + b"\0"
                    for index, child in entries]
        return (item(version, name, 1, slot)[:-1]
                + compound("components", sequence("minecraft:container", 10, *contents)) + b"\0")

    inventory = sequence("Inventory", 10,
                         shelf("oak_shelf", 0, [(2, "apple"), (0, "gold_ingot"), (0, "iron_ingot"), (3, "coal")]),
                         shelf("chiseled_bookshelf", 1, [(4, "book")]),
                         shelf("spruce_shelf", 2, []))
    player.write_bytes(gzip.compress(compound("", integer("DataVersion", version), compound("data", inventory))))
    for release, protocol in (("12", 361), ("20.80", 671), ("26.70", 2259)):
        case = work / release
        case.mkdir()
        tables = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, *tables, release, desktop_source=source,
                                                   normalize_warning=normalize_item_block_entity_warning)
        assert_matching_records(stock, native, "shelf items and positional inventories")
        output = stock[b"~local_player"]
        if protocol == 2259:
            assert all(b"minecraft:" + name in output for name in (b"apple", b"iron_ingot", b"book"))
        else:
            assert b"minecraft:oak_shelf" not in output and b"minecraft:apple" not in output
        assert b"minecraft:gold_ingot" not in output and b"minecraft:coal" not in output
        print(f"Shelf and chiseled bookshelf items matched Chunker on Bedrock 1.{release}")


def compare_chunk_data_versions(args, reference, work):
    world = work / "source"
    create_world(world, player=False)
    chunks = []
    # The world reader keeps the 1.19.4 resolver for compatible sections copied
    # from both older and newer releases, regardless of the chunk data version.
    for x, version, name in ((0, 2865, "stone"), (1, 3337, "dirt"), (2, 3465, "deepslate")):
        palette = sequence("palette", 10, text("Name", "minecraft:" + name) + b"\0")
        biomes = sequence("palette", 8, nbt_string("minecraft:plains"))
        section = tag(1, "Y", b"\x04") + compound("block_states", palette) + compound("biomes", biomes) + b"\0"
        chunk = compound("", integer("DataVersion", version), integer("xPos", x), integer("zPos", 0),
                         text("Status", "minecraft:full"), sequence("sections", 10, section))
        chunks.append((x, chunk))
    write_region(world / "region/r.0.0.mca", *chunks)
    for target, protocol in (("20.80", 671), ("26.70", 2259)):
        case = work / target
        case.mkdir()
        terrain, rules = make_tables(reference, case, "1.19.4", 3337, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target, "1.19.4")
        for x, name in enumerate((b"stone", b"dirt", b"deepslate")):
            assert b"minecraft:" + name in stock[struct.pack("<ii", x, 0) + b"/\x04"]
        assert_matching_records(stock, native, f"Mixed chunk versions to Bedrock 1.{target}")
    print("Compatible Anvil chunks from mixed Java versions used the world's resolver and matched Chunker")


def compare_section_biome_priority(args, reference, work):
    for source, version in (("1.19.4", 3337), ("26.4", 5128)):
        world = work / source
        create_world(world, player=False, version=version)
        namespaced = version >= 4786
        folder = world / "dimensions/minecraft/overworld/region" if namespaced else world / "region"
        block_name = "id" if version >= 5023 else "Name"
        blocks = compound("block_states", sequence("palette", 10, text(block_name, "minecraft:stone") + b"\0"))
        forest = sequence("palette", 8, nbt_string("minecraft:forest"))
        plains = sequence("palette", 8, nbt_string("minecraft:plains"))
        sections = (
            tag(1, "Y", struct.pack("b", -4)) + b"\0",
            tag(1, "Y", b"\x04") + blocks + (compound("biomes", forest) if namespaced else forest) + b"\0",
            tag(1, "Y", b"\x05") + blocks + compound("noise_biomes" if namespaced else "biomes", plains) + b"\0",
        )
        chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                         text("Status", "minecraft:full"), sequence("sections", 10, *sections),
                         tag(11, "Biomes", struct.pack(">Iiii", 3, 6, 6, 6)))
        write_region(folder / "r.0.0.mca", (0, chunk))

        for release, protocol in (("20.80", 671), ("26.70", 2259)):
            case = work / (source + "-" + release)
            case.mkdir()
            terrain, rules = make_tables(reference, case, source, version, protocol)
            stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release,
                                                        desktop_source=source)
            assert_matching_records(stock, native, f"Java {source} section biomes to Bedrock 1.{release}")
            output = stock[bytes(8) + b"+"]
            assert b"\x04\0\0\0" in output[512:], "The forest palette must survive the stale legacy biome tag"
            print(f"Java {source} section biomes took precedence and matched Bedrock 1.{release}")


def compare_overlapping_item_frames(args, reference, work):
    source, version = "1.19.4", 3337
    world = work / "source"
    create_world(world, version=version)
    frames = [
        item_frame(version, "item_frame", 0, 64, 0, 2, item(version, "apple", 2)),
        item_frame(version, "glow_item_frame", 0, 64, 0, 3, item(version, "stick", 1)),
        item_frame(version, "item_frame", 12, -16, 0, 4),
        item_frame(version, "item_frame", 16, 64, 1, 5, item(version, "gold_ingot", 1)),
        item_frame(version, "glow_item_frame", 1, 64, -1, 2, item(version, "emerald", 1)),
    ]
    entities = compound("", integer("DataVersion", version), tag(11, "Position", struct.pack(">iii", 2, 0, 0)),
                        sequence("Entities", 10, *frames))
    write_region(world / "entities/r.0.0.mca", (0, entities))

    for release, protocol in (("20.80", 671), ("26.70", 2259)):
        case = work / release
        case.mkdir()
        terrain, rules = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release,
                                                    desktop_source=source, normalize_warning=normalize_item_block_entity_warning)
        records = stock[bytes(8) + b"\x31"]
        assert records.count(b"\x05\0Chest") == 3
        assert records.count(b"\x09\0ItemFrame") == 3 and records.count(b"\x0d\0GlowItemFrame") == 2
        assert b"minecraft:gold_ingot" in records and b"minecraft:emerald" in records
        assert b"\x04\0Sign" in records
        assert_matching_records(stock, native, f"overlapping item frames to Bedrock 1.{release}")
        print(f"Overlapping item frames and existing block entities matched Chunker on Bedrock 1.{release}")


def compare_unknown_block_entities(args, reference, work):
    cases = (("1.8.8", 0, "12", 361), ("1.12.1", 1241, "20.80", 671),
             ("1.19.4", 3337, "20.80", 671), ("26.4", 5128, "26.70", 2259))
    for source, version, target, protocol in cases:
        case = work / source
        world = case / "source"
        world.mkdir(parents=True)
        if version < 1519:
            metadata = [integer("version", 19133), text("generatorName", "default")]
        else:
            metadata = [compound("WorldGenSettings")]
        if version:
            metadata.extend((integer("DataVersion", version), compound("Version", integer("Id", version))))
        level = compound("", compound("Data", *metadata))
        (world / "level.dat").write_bytes(gzip.compress(level))

        apple = item(version, "apple", 3, 0)
        chest_id = "Chest" if version < 819 else ("minecraft:chest" if version < 1519 else "CHEST")
        chest = (text("id", chest_id) + integer("x", 0) + integer("y", 64) +
                 integer("z", 0) + sequence("Items", 10, apple) + b"\0")
        unknown = (text("id", "Example:Custom_Container") + integer("x", 1) + integer("y", 64) +
                   integer("z", 0) + compound("payload", text("title", 'mod "sample"')) + b"\0")
        without_id = (integer("x", 2) + integer("y", 64) + integer("z", 0) +
                      tag(7, "data", struct.pack(">I", 2) + bytes([1, 255])) +
                      sequence("samples", 3, struct.pack(">i", 7)) + b"\0")
        orphan = (text("id", chest_id) + integer("x", 0) + integer("y", 80) +
                  integer("z", 0) + text("CustomName", "AbsentSectionChest") + b"\0")
        tiles = (chest, unknown, unknown, without_id, orphan)
        if version >= 1519:
            stale_chest = (text("id", chest_id) + integer("x", 5) + integer("y", 64) +
                           integer("z", 0) + sequence("Items", 10, item(version, "diamond", 2, 0)) + b"\0")
            sign_text = compound("front_text", sequence("messages", 8, *(nbt_string('"Stale sign"') for _ in range(4))))
            stale_sign = (text("id", "minecraft:sign") + integer("x", 6) + integer("y", 64) +
                          integer("z", 0) + sign_text + b"\0")
            tiles += (stale_chest, stale_sign)
            storage = ("barrel", "blast_furnace", "brewing_stand", "dispenser", "dropper",
                       "ender_chest", "furnace", "hopper", "smoker")
            tiles += tuple(text("id", "minecraft:" + name) + integer("x", x) + integer("y", 64)
                           + integer("z", 1) + sequence("Items", 10, item(version, "iron_ingot", 5, 0)) + b"\0"
                           for x, name in enumerate(storage))
        y = tag(1, "Y", b"\x04")
        if version < 1519:
            raw_blocks = bytes([54] + [1] * 4095)
            data = bytes([2]) + bytes(2047)
            section = (y + tag(7, "Blocks", struct.pack(">I", 4096) + raw_blocks) +
                       tag(7, "Data", struct.pack(">I", 2048) + data) + b"\0")
            fields = compound("Level", integer("xPos", 0), integer("zPos", 0), tag(1, "TerrainPopulated", b"\1"),
                              sequence("Sections", 10, section), tag(7, "Biomes", struct.pack(">I", 256) + bytes([1] * 256)),
                              sequence("TileEntities", 10, *tiles))
        else:
            name_key, states_key = ("id", "properties") if version >= 5023 else ("Name", "Properties")
            chest_state = text(name_key, "minecraft:chest") + compound(states_key, text("facing", "north"),
                          text("type", "single"), text("waterlogged", "false")) + b"\0"
            palette = sequence("palette", 10, text(name_key, "minecraft:stone") + b"\0", chest_state)
            data = tag(12, "data", struct.pack(">IQ", 256, 1) + bytes(8 * 255))
            biome = sequence("palette", 8, nbt_string("minecraft:plains"))
            section = y + compound("block_states", palette + data) + compound("biomes", biome) + b"\0"
            future = text("id", "minecraft:shelf") + integer("x", 3) + integer("y", 64) + integer("z", 0) + b"\0"
            fields = (integer("xPos", 0) + integer("zPos", 0) + text("Status", "minecraft:full") +
                      sequence("sections", 10, section) + sequence("block_entities", 10, *tiles, *((future,) if version == 3337 else ())))
        dimension = world / "dimensions/minecraft/overworld" if version >= 4786 else world
        write_region(dimension / "region/r.0.0.mca", (0, compound("", integer("DataVersion", version), fields)))
        terrain, rules = make_tables(reference, case, source, version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, target, desktop_source=source)
        output = stock[bytes(8) + b"1"]
        assert b"Chest" in output and b"minecraft:apple" in output
        assert b"Custom_Container" not in output and b"samples" not in output
        assert b"AbsentSectionChest" not in output
        if version >= 1519:
            assert b"minecraft:diamond" in output and b"Stale sign" in output
            assert output.count(b"minecraft:iron_ingot") == len(storage)
        assert_matching_records(stock, native, f"{source} to {target} unknown block entities")

        direct = case / "direct"
        result = subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, direct],
                                capture_output=True, check=True)
        warnings = [line for line in result.stderr.splitlines() if line.startswith(b"Missing block entity mapping")]
        assert len(warnings) == (3 if version == 3337 else 2), warnings
        subprocess.run([*reference, "WorldReference", "dump", direct / "db", direct / "records.bin"], check=True)
        assert_matching_records(stock, read_records(direct / "records.bin"), f"{source} to {target} CLI unknown block entities")
    print("Unknown block entity omission and diagnostics matched Chunker across legacy and modern worlds")


def compare_block_entity_remapping(args, reference, work):
    version = 3337
    world = work / "source"
    create_world(world, player=False)
    mapping = {"identifiers": [
        {"old_identifier": "minecraft:chest", "new_identifier": "minecraft:barrel"},
        {"old_identifier": "minecraft:trapped_chest", "new_identifier": "minecraft:air"},
        {"old_identifier": "minecraft:note_block", "new_identifier": "example:music"},
        {"old_identifier": "minecraft:oak_slab", "new_identifier": "minecraft:mangrove_slab",
         "new_state_values": {"minecraft:vertical_half": "top"}},
    ]}
    (world / "block_mappings.chunker.json").write_text(json.dumps(mapping), encoding="utf-8")

    def block(name, properties):
        return text("Name", name) + compound("Properties", *(text(key, value) for key, value in properties.items())) + b"\0"

    chest = {"facing": "south", "type": "single", "waterlogged": "false"}
    palette = sequence("palette", 10, block("minecraft:chest", chest), block("minecraft:trapped_chest", chest),
        block("minecraft:note_block", {"instrument": "harp", "note": "9", "powered": "false"}), block("minecraft:dirt", {}))
    words = [0x3333333333333210] + [0x3333333333333333] * 255
    packed = tag(12, "data", struct.pack(">I256Q", len(words), *words))
    biome = sequence("palette", 8, nbt_string("minecraft:plains"))
    section = tag(1, "Y", b"\x04") + compound("block_states", palette + packed) + compound("biomes", biome) + b"\0"

    def tile(name, x, items):
        return text("id", name) + integer("x", x) + integer("y", 64) + integer("z", 0) + sequence("Items", 10, *items) + b"\0"

    tiles = sequence("block_entities", 10, tile("minecraft:chest", 0, [item(version, "oak_slab", 12, 0)]),
                     tile("minecraft:trapped_chest", 1, [item(version, "apple", 7, 0)]))
    chunk = compound("", integer("DataVersion", version), integer("xPos", 0), integer("zPos", 0),
                     text("Status", "minecraft:full"), sequence("sections", 10, section), tiles)
    write_region(world / "region/r.0.0.mca", (0, chunk))

    terrain, rules = make_tables(reference, work, "1.19.4", version, 671)
    stock, native, _, _ = run_world_conversion(args, reference, work, world,
        terrain, rules, "20.80", desktop_source="1.19.4", desktop_options={"blockMappings": mapping})
    palette = stock[bytes(8) + b"/\x04"]
    assert b"minecraft:barrel" in palette and b"example:music" in palette
    tiles = stock[bytes(8) + b"\x31"]
    assert b"minecraft:mangrove_slab" in tiles
    assert b"minecraft:apple" not in tiles
    assert b"\x05\x00Music" in tiles and b"\x05\x00Chest" in tiles
    assert_matching_records(stock, native, "generated and explicit block entities under remapping")
    print("Explicit chests, generated note-block entities, and blocks remapped to air matched Chunker, including nested inventory")


def compare_custom_dimensions(args, reference, work):
    version = 3837
    world = work / "source"
    create_world(world, player=False, version=version)
    for name, folder in (("skylands", "region"), ("archive", "DIM-1/region")):
        region = world / "dimensions" / "example" / name / "region"
        region.mkdir(parents=True)
        copyfile(world / folder / "r.0.0.mca", region / "r.0.0.mca")
    definitions = {"dimensions": [
        {"identifier": "example:converted", "biomeHeight": 13, "fallbackBiome": "hell"},
        {"identifier": "example:skylands", "biomeHeight": 16, "fallbackBiome": "plains"}
    ]}
    remapping = {"minecraft:overworld": "example:converted", "example:skylands": "minecraft:overworld",
                 "example:archive": "example:archive"}
    (world / "custom_dimensions.chunker.json").write_text(json.dumps(definitions), encoding="utf-8")
    (world / "dimension_mappings.chunker.json").write_text(json.dumps(remapping), encoding="utf-8")
    player = compound("Player", text("Dimension", "example:skylands"),
                      sequence("Inventory", 10, filled_map(version, 77, 8)))
    (world / "level.dat").write_bytes(gzip.compress(compound("", compound(
        "Data", integer("DataVersion", version), compound("Version", integer("Id", version)),
        text("LevelName", "Custom dimensions"), compound("WorldGenSettings"), player
    ))))
    maps = world / "data"
    maps.mkdir()
    for identifier, dimension in ((77, "example:skylands"), (78, "example:archive")):
        data = compound("", integer("DataVersion", version), compound("data", text("dimension", dimension)))
        (maps / f"map_{identifier}.dat").write_bytes(gzip.compress(data))
    write_region(world / "dimensions/example/skylands/poi/r.0.0.mca",
                 (0, portal_poi(version, [(x, y, 0) for y in range(64, 67) for x in (2, 3)])))

    for release, protocol in (("20.80", 671), ("26.70", 2259)):
        case = work / release
        case.mkdir()
        terrain, rules = make_tables(reference, case, "1.20.5", version, protocol)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, release,
                                                   desktop_source="1.20.5", desktop_options={
                                                       "customDimensions": definitions, "dimensionMappings": remapping
                                                   })
        for identifier in (1000, 1002):
            assert bytes(8) + struct.pack("<I", identifier) + b"/\x04" in stock
        assert bytes(8) + b"/\x04" in stock
        assert b"\x03\x0b\x00DimensionId" + struct.pack("<I", 1001) in stock[b"~local_player"]
        assert b"\x05\x00DimId\0\0\0\0" in stock[b"portals"]
        assert b"map_77" in stock and b"map_78" in stock
        if protocol > 944:
            names = stock[b"DimensionNameIdTable"]
            assert b"example:converted" + struct.pack("<I", 1000) in names
            assert b"example:archive" + struct.pack("<I", 1002) in names
            assert b"example:skylands" not in names
        else:
            assert b"DimensionNameIdTable" not in stock
        assert_matching_records(stock, native, case.name)
    print("Custom dimension discovery, declarations, maps, remaps and Bedrock name table matched Chunker")


def compare_replaced_vanilla_dimension(args, reference, work):
    source, version = "1.20.5", 3837
    world = work / "source"
    create_world(world, player=False, version=version)
    replacement = world / "dimensions/minecraft/overworld/region"
    replacement.mkdir(parents=True)
    copyfile(world / "DIM-1/region/r.0.0.mca", replacement / "r.0.0.mca")
    definitions = {"dimensions": [
        {"identifier": "minecraft:overworld", "biomeHeight": 16, "fallbackBiome": "nether_wastes"}
    ]}
    (world / "custom_dimensions.chunker.json").write_text(json.dumps(definitions), encoding="utf-8")
    level = world / "level.dat"
    metadata = gzip.decompress(level.read_bytes())
    player = compound("Player", text("Dimension", "minecraft:overworld"))
    level.write_bytes(gzip.compress(metadata[:-2] + player + metadata[-2:]))
    maps = world / "data"
    maps.mkdir()
    for map_id, dimension in ((11, text("dimension", "minecraft:overworld")), (12, tag(1, "dimension", b"\0"))):
        data = compound("", integer("DataVersion", version), compound("data", dimension))
        (maps / f"map_{map_id}.dat").write_bytes(gzip.compress(data))

    case = work / "26.70"
    case.mkdir()
    terrain, rules = make_tables(reference, case, source, version, 2259)
    stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, "26.70", source,
                                                desktop_options={"customDimensions": definitions})
    assert b"minecraft:overworld" + struct.pack("<I", 1000) in stock[b"DimensionNameIdTable"]
    assert b"minecraft:netherrack" in stock[bytes(8) + struct.pack("<I", 1000) + b"/\x04"]
    assert bytes(8) + b"/\x04" not in stock
    assert b"DimensionId" + struct.pack("<I", 1000) in stock[b"~local_player"]
    assert b"dimension" + struct.pack("<i", 1000) in stock[b"map_11"]
    assert b"dimension" + struct.pack("<i", 0) in stock[b"map_12"]
    assert_matching_records(stock, native, "replaced vanilla dimension")
    print("The replaced vanilla dimension matched Chunker's directory, map IDs, and Bedrock records")


def compare_colliding_dimensions(args, reference, work):
    def hash_name(name):
        value = 0
        for character in name.encode("ascii"):
            value = (value * 31 + character) & 0xFFFFFFFF
        return value ^ (value >> 16)

    identical = ["example:" + "".join("a1" if index & (1 << bit) else "_o" for bit in range(5))
                 for index in range(18)]
    assert len({hash_name(name) for name in identical}) == 1
    splitter = [[], []]
    others = []
    for index in range(4096):
        name = f"example:dimension_{index}"
        hashed = hash_name(name)
        if hashed & 63 == 7:
            splitter[(hashed >> 6) & 1].append(name)
        else:
            others.append(name)
    assert min(map(len, splitter)) >= 10
    # Fill a single bucket at capacity 64 and then grow. Six entries become a list,
    # while the other eight rebuild the tree in the newly allocated bucket.
    split = splitter[0][:6] + splitter[1][:8] + others[:50] + splitter[0][6:8] + splitter[1][8:10]
    version = 3837
    same = identical[:16] + others[:50] + identical[16:]
    for label, dimensions in (("same-hash", same), ("split-tree", split)):
        case = work / label
        world = case / "source"
        create_world(world, player=False, version=version)
        definitions = {"dimensions": [{"identifier": name, "biomeHeight": 24, "fallbackBiome": "plains"}
                                      for name in dimensions]}
        (world / "custom_dimensions.chunker.json").write_text(json.dumps(definitions), encoding="utf-8")
        for name in (dimensions[0], dimensions[-1]):
            region = world / "dimensions" / "example" / name.split(":")[1] / "region"
            region.mkdir(parents=True)
            copyfile(world / "region/r.0.0.mca", region / "r.0.0.mca")
        terrain, rules = make_tables(reference, case, "1.20.5", version, 2259)
        stock, native, _, _ = run_world_conversion(args, reference, case, world, terrain, rules, "26.70", "1.20.5",
                                                   desktop_options={"customDimensions": definitions})
        table = stock[b"DimensionNameIdTable"]
        for index, name in enumerate(dimensions, 1000):
            assert name.encode() + struct.pack("<I", index) in table
        assert_matching_records(stock, native, label)
        print(f"Custom dimensions with {label} bucket order matched Chunker byte for byte")



def compare_linked_portals(args, reference, work, terrain, rules):
    world = work / "source"
    create_world(world, player=False)
    height = range(64, 67)
    write_region(world / "poi/r.-1.0.mca",
                 (31, portal_poi(3337, [(-1, y, 3) for y in height] + [(-5, y, z) for y in height for z in (5, 6)])))
    write_region(world / "poi/r.0.0.mca",
                 (0, portal_poi(3337, [(0, y, 3) for y in height])),
                 (1, portal_poi(3337, [(20, y, z) for y in height for z in (3, 4)], valid=False)))
    write_region(world / "DIM-1/poi/r.0.0.mca",
                 (0, portal_poi(3337, [(x, y, 8) for y in height for x in (0, 1, 2)])))
    stock, native, _, _ = run_world_conversion(args, reference, work, world, terrain, rules, "20.80")
    for label, records in (("expected", stock), ("native", native)):
        payload = records.pop(b"portals")
        assert payload.count(b"\x05\x00DimId") == 3, "The portal group crossing a region boundary must be counted once"
        (work / f"{label}-portals.nbt").write_bytes(payload)
    # Chunker emits portal entries in async POI completion order.
    subprocess.run([*reference, "WorldReference", "compare-portals",
                    work / "expected-portals.nbt", work / "native-portals.nbt"], check=True)
    assert_matching_records(stock, native, work.name)

    # A 21-block portal spans three columns. The file names put region 10 before
    # region 9 lexically, which would let each end start its own portal group.
    write_region(world / "poi/r.9.0.mca",
                 (30, portal_poi(3337, [(x, y, 0) for y in height for x in range(5102, 5104)])),
                 (31, portal_poi(3337, [(x, y, 0) for y in height for x in range(5104, 5120)])))
    write_region(world / "poi/r.10.0.mca",
                 (0, portal_poi(3337, [(x, y, 0) for y in height for x in range(5120, 5123)])))
    wide = work / "wide"
    subprocess.run([args.native, "java-bedrock-world", world, terrain, rules, wide], check=True)
    subprocess.run([*reference, "WorldReference", "dump", wide / "db", wide / "records.bin"], check=True)
    portals = read_records(wide / "records.bin")[b"portals"]
    assert portals.count(b"\x05\x00DimId") == 4, "The wide portal must add one additional record"
    assert b"\x01\x04\x00Span\x15\x03\x03\x00TpX" + struct.pack("<i", 5102) in portals
    print("Portal records matched Chunker across dimensions, and a wide portal stayed intact")


def compare_full_desktop_matrix(args, reference, work, source_world, source, version):
    directory_context = nullcontext(args.profiles) if args.profiles else TemporaryDirectory(dir=work)
    with directory_context as directory:
        profiles = Path(directory)
        releases = [(release, f"1.{release}" if "." in release else f"1.{release}.0", protocol)
                    for release, protocol in ALL_BEDROCK_TARGETS]
        if args.profiles is None:
            make_packaged_profiles(reference, profiles, source, version,
                                   [(target, protocol) for _, target, protocol in releases])

        def compare(entry):
            release, target, _ = entry
            profile = profiles / f"java-{source}-bedrock-{target}"
            with TemporaryDirectory(dir=work) as scratch:
                stock, native, _, _ = run_world_conversion(
                    args, reference, Path(scratch), source_world, profile / "terrain.fcb", profile / "level.nbt",
                    release, source, normalize_warning=normalize_item_block_entity_warning)
                assert_matching_records(stock, native, f"Java {source} to Bedrock 1.{release}")
                return release, len(stock)

        workers = min(4, max(1, (os.cpu_count() or 1) // 2))
        with ThreadPoolExecutor(max_workers=workers) as pool:
            for release, count in pool.map(compare, releases):
                print(f"Java {source} to Bedrock 1.{release}: {count} world records matched byte for byte")


def write_release_profiles(reference, destination):
    targets = [(f"1.{release}" if "." in release else f"1.{release}.0", protocol)
               for release, protocol in ALL_BEDROCK_TARGETS]

    def package(group):
        source, version = group
        make_packaged_profiles(reference, destination, source, version, targets)
        return source

    # Keep one JVM per source group.
    workers = min(4, max(1, (os.cpu_count() or 1) // 2))
    with ThreadPoolExecutor(max_workers=workers) as pool:
        for source in pool.map(package, JAVA_PROFILE_SOURCES):
            for target, _ in targets:
                print(f"Packaged profile Java {source} to Bedrock {target}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=lambda p: Path(p).resolve())
    parser.add_argument("reference_jar", type=lambda p: Path(p).resolve())
    parser.add_argument("--java", default="java")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--matrix", action="store_true", help="Run the expanded source and target version matrix")
    mode.add_argument("--package-profiles", type=Path, help="Write the conversion tables for the portable releases to this file")
    parser.add_argument("--profiles", type=Path, help="Use the packaged profiles in the version matrix")
    args = parser.parse_args()
    if args.profiles is not None and (not args.matrix or not args.profiles.is_dir()):
        parser.error("--profiles requires --matrix and an existing profile directory")
    with TemporaryDirectory() as directory:
        work = Path(directory)
        java = Path(args.java)
        compiler = java.with_name("javac.exe" if java.suffix == ".exe" else "javac")
        subprocess.run([str(compiler), "-cp", args.reference_jar, "-d", work,
                        ROOT / "native/tests/TerrainReference.java", ROOT / "native/tests/WorldReference.java"], check=True)
        reference = [str(java), "-Xmx384M", "-cp", os.pathsep.join(map(str, (args.reference_jar, work)))]
        if args.package_profiles:
            profiles = work / "profiles"
            write_release_profiles(reference, profiles)
            subprocess.run([args.native, "pack-profiles", profiles, args.package_profiles], check=True)
            return
        terrain, rules = make_tables(reference, work, "1.19.4", 3337, 671)
        world = work / "source"
        create_world(world)
        count, reference_time, native_time = compare_world(args, reference, work, world, terrain, rules, "20.80")
        print(f"Java 1.19.4 to Bedrock 1.20.80: {count} world records matched byte for byte")
        print(f"Fixture across three dimensions, Chunker {reference_time:.2f} s, native {native_time:.2f} s")
        compare_desktop_dispatch(args, reference, work / "desktop")

        if args.matrix:
            compare_converter_settings(args, reference, work / "converter-settings", terrain, rules)
            compare_disabled_items(args, reference, work / "no-items")
            compare_numeric_worlds(args, reference, work)
            compare_disabled_legacy_connections(args, reference, work / "legacy-connections")
            compare_numeric_block_remapping(args, reference, work / "numeric-remapping")
            compare_legacy_targets(args, reference, work, world, "1.19.4", 3337, LEGACY_TARGETS)
            downgrade = work / "downgrade-source"
            create_world(downgrade, version=3837)
            compare_legacy_targets(args, reference, work, downgrade, "1.20.5", 3837, DOWNGRADE_TARGETS)
            compare_cushion(args, reference, work / "cushion")
            compare_cave_experiment(args, reference, work / "cave-experiment")
            for source, version in MODERN_SOURCES:
                source_world = work / source
                create_world(source_world, version=version)
                if args.profiles is not None or source in FULL_DESKTOP_MATRIX_SOURCES:
                    compare_full_desktop_matrix(args, reference, work, source_world, source, version)
                    continue
                if version < 3837:
                    targets = list(BEDROCK_1_20_TARGETS)
                else:
                    targets = [("26.70", 2259), ("20.80", 671)]
                if version == 3337:
                    targets += RECENT_BEDROCK_TARGETS
                for release, target in targets:
                    if version == 3337 and target == 671:
                        continue
                    with TemporaryDirectory(dir=work) as directory:
                        case = Path(directory)
                        mapping, metadata = make_tables(reference, case, source, version, target)
                        count, _, _ = compare_world(args, reference, case, source_world, mapping, metadata,
                                                    release, version)
                        print(f"Java {source} to Bedrock 1.{release}: {count} world records matched byte for byte")
                        if version == 3337:
                            missing = case / "mixed-table-output"
                            result = subprocess.run([args.native, "java-bedrock-world", source_world, mapping, rules, missing],
                                                    capture_output=True, check=False)
                            assert result.returncode == 1 and b"target different conversion versions" in result.stderr
                            assert not missing.exists()

            for source, version in (*EARLY_SOURCES, COMPLETE_OLDER_SOURCES[0]):
                if source in FULL_DESKTOP_MATRIX_SOURCES:
                    numeric_world = work / (source + "-numeric-source")
                    create_numeric_world(numeric_world, version)
                    compare_full_desktop_matrix(args, reference, work, numeric_world, source, version)

            for source, version in FLATTENED_SOURCES:
                with TemporaryDirectory(dir=work) as directory:
                    case = Path(directory)
                    source_world = case / "source"
                    create_flattened_world(source_world, version)
                    if source in FULL_DESKTOP_MATRIX_SOURCES:
                        compare_full_desktop_matrix(args, reference, case, source_world, source, version)
                        continue
                    mapping, metadata = make_tables(reference, case, source, version, 671)
                    stock, native, _, _ = run_world_conversion(args, reference, case, source_world, mapping, metadata, "20.80")
                    assert {bytes(8) + b"/\0", bytes(8) + b"+"} <= stock.keys(), "The fixture must emit a palette and biomes"
                    assert_matching_records(stock, native, source)
                    print(f"Java {source} to Bedrock 1.20.80: {len(stock)} flattened world records matched byte for byte")

        # A terrain-only database from the large fixture exercises real compressed tables.
        fixture = ROOT / "cli/src/test/resources/integration/worlds/JAVA_1_19_4.zip"
        compare_real_columns(args, reference, work / "real-columns", terrain, rules, fixture)
        modern_terrain, modern_rules = compare_real_block_entities(args, reference, work / "real-block-entities")
        for source, version in COMPLETE_OLDER_SOURCES[:-1]:
            with TemporaryDirectory(prefix=f"complete-{source}-", dir=work) as directory:
                legacy = Path(directory)
                legacy_terrain, legacy_rules = make_tables(reference, legacy, source, version, 671)
                compare_complete_world(args, reference, legacy, legacy_terrain, legacy_rules, source, "20.80",
                                       desktop=source in ("1.12.2", "1.16.5"))
        with TemporaryDirectory(prefix="complete-1.19.4-", dir=work) as directory:
            compare_complete_world(args, reference, Path(directory), terrain, rules, "1.19.4", "20.80", desktop=True)
        with TemporaryDirectory(prefix="complete-1.20.5-", dir=work) as directory:
            compare_complete_world(args, reference, Path(directory), modern_terrain, modern_rules,
                                   "1.20.5", "26.70", desktop=True)
        if args.matrix:
            old_profiles = [("1.12.2", 1343, "12", 361), ("1.12.2", 1343, "14.30", 389),
                            ("1.12.2", 1343, "17", 440), ("1.12.2", 1343, "19.60", 568),
                            ("1.15.2", 2230, "14.30", 389), ("1.15.2", 2230, "17", 440),
                            ("1.15.2", 2230, "19.60", 568),
                            ("1.16.5", 2586, "14.30", 389), ("1.16.5", 2586, "17", 440),
                            ("1.16.5", 2586, "17.30", 465), ("1.16.5", 2586, "19.60", 568),
                            ("1.19.4", 3337, "12", 361), ("1.19.4", 3337, "17.30", 465),
                            ("1.19.4", 3337, "18.30", 503), ("1.20.5", 3837, "14.30", 389),
                            ("1.20.5", 3837, "17", 440), ("1.20.5", 3837, "18.30", 503),
                            ("1.20.5", 3837, "19.60", 568)]
            for source, version, release, protocol in old_profiles:
                with TemporaryDirectory(dir=work) as directory:
                    legacy = Path(directory)
                    mapping, metadata = make_tables(reference, legacy, source, version, protocol)
                    compare_complete_world(args, reference, legacy, mapping, metadata, source, release,
                                           legacy_actors=protocol < 503, desktop=source in FULL_DESKTOP_MATRIX_SOURCES)
            for source, version in COMPLETE_OLDER_SOURCES:
                with TemporaryDirectory(dir=work) as directory:
                    latest = Path(directory)
                    latest_terrain, latest_rules = make_tables(reference, latest, source, version, 2259)
                    compare_complete_world(args, reference, latest, latest_terrain, latest_rules, source, "26.70")
        scenarios = (
            ("remapping", compare_world_remapping),
            ("custom-dimensions", compare_custom_dimensions),
            ("replaced-vanilla-dimension", compare_replaced_vanilla_dimension),
            ("colliding-dimensions", compare_colliding_dimensions),
            ("world-settings", compare_world_settings),
            ("world-experiments", compare_world_experiments),
            ("block-remapping", compare_block_remapping),
            ("custom-blocks", compare_custom_blocks),
            ("vanilla-state-remapping", compare_vanilla_state_remapping),
            ("colliding-state-remapping", compare_colliding_state_remapping),
            ("item-variant-remapping", compare_item_variant_remapping),
            ("typed-inventory-remapping", compare_typed_inventory_remapping),
            ("nested-items", compare_nested_items),
            ("spawn-egg-overrides", compare_spawn_egg_overrides),
            ("player-head-items", compare_player_head_items),
            ("campfire-items", compare_campfire_items),
            ("lectern-and-jukebox-items", compare_lectern_and_jukebox_items),
            ("spawner-items", compare_spawner_items),
            ("sign-items", compare_sign_items),
            ("beehive-items", compare_beehive_items),
            ("command-and-beacon-items", compare_command_and_beacon_items),
            ("processing-container-items", compare_processing_container_items),
            ("ignored-inventory-metadata", compare_ignored_inventory_metadata),
            ("builder-block-items", compare_builder_block_items),
            ("shelf-items", compare_shelf_items),
            ("block-entity-remapping", compare_block_entity_remapping),
            ("recent-block-entities", compare_recent_block_entities),
            ("downgrade-items", compare_downgrade_items),
            ("item-property-diagnostics", compare_item_property_diagnostics),
            ("downgrade-legacy-items", compare_downgrade_legacy_items),
            ("numeric-potions", compare_numeric_potions),
            ("adventure-inventory", compare_adventure_inventory),
            ("lodestone-compasses", compare_lodestone_compasses),
            ("frame-sherd-downgrade", compare_downgrade_frame_and_sherds),
            ("mixed-chunk-data-versions", compare_chunk_data_versions),
            ("section-biome-priority", compare_section_biome_priority),
            ("overlapping-item-frames", compare_overlapping_item_frames),
            ("unknown-block-entities", compare_unknown_block_entities),
        )
        for name, compare in scenarios:
            with TemporaryDirectory(dir=work) as directory:
                compare(args, reference, Path(directory) / name)
        with TemporaryDirectory(dir=work) as directory:
            compare_launcher(args, reference, Path(directory) / "launcher")
        with TemporaryDirectory(dir=work) as directory:
            compare_linked_portals(args, reference, Path(directory) / "linked-portals", terrain, rules)
        region = work / "r.0.0.mca"
        with ZipFile(fixture) as archive:
            region.write_bytes(archive.read("region/r.0.0.mca"))
        raw_records, database_records, db = (work / name for name in ("terrain.bin", "db.bin", "terrain-db"))
        with raw_records.open("wb") as stream:
            subprocess.run([args.native, "java-bedrock-terrain", region, terrain], stdout=stream, check=True)
        subprocess.run([args.native, "java-bedrock-terrain-db", region, terrain, db], check=True)
        subprocess.run([*reference, "WorldReference", "dump", db, database_records], check=True)
        terrain_data = read_records(raw_records)
        assert terrain_data == read_records(database_records)
        assert uses_raw_zlib(db), "Expected raw zlib compression in a terrain table data block"

        crossing = work / "crossing"
        crossing.mkdir()
        crossing_world = crossing / "source"
        create_world(crossing_world, painting_x=15)
        count, _, _ = compare_world(args, reference, crossing, crossing_world, terrain, rules, "20.80")
        print(f"Painting at a column boundary: {count} world records matched byte for byte")
        print(f"{len(terrain_data):,} terrain records read byte-for-byte through the Chunker LevelDB client")


if __name__ == "__main__":
    main()
