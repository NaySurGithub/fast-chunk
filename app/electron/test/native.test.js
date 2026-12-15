import {execFile} from "node:child_process";
import {promisify} from "node:util";
import {fileURLToPath} from "node:url";
import {it} from "node:test";
import assert from "node:assert/strict";
import {mkdtemp, readFile, rm, writeFile} from "node:fs/promises";
import {tmpdir} from "node:os";
import {join} from "node:path";
import {deflateSync, gzipSync, inflateSync} from "node:zlib";
import JSZip from "jszip";
import {detectWorldVersion} from "../src/native.js";

const exec = promisify(execFile);
const filename = process.platform === "win32" ? "fast-chunk-native.exe" : "fast-chunk-native";
const native = fileURLToPath(new URL("../../../native/build/package/" + filename, import.meta.url));
const worlds = new URL("../../../cli/src/test/resources/integration/worlds/", import.meta.url);

it("returns the same input IDs and writer list for the reference worlds", async () => {
    const directory = await mkdtemp(join(tmpdir(), "fast-chunk-level-"));
    const level = join(directory, "level.dat");
    try {
        const fixtureNames = [
            "BEDROCK_R12",
            "BEDROCK_R18_30",
            "BEDROCK_R19_30",
            "BEDROCK_R20_80",
            "JAVA_1_12_2",
            "JAVA_1_15_2",
            "JAVA_1_16_5",
            "JAVA_1_19_4",
            "JAVA_1_20_5"
        ];

        for (const id of fixtureNames) {
            const zip = await JSZip.loadAsync(await readFile(new URL(id + ".zip", worlds)));
            await writeFile(level, await zip.file("level.dat").async("nodebuffer"));
            const detected = await detectWorldVersion(level);

            assert.equal(detected.input.id, id);
            assert.equal(detected.writers.length, 126);
            assert.deepEqual(detected.input, detected.writers.find(writer => writer.id === id));
            assert.deepEqual(detected.formats, [
                {id: "BEDROCK", label: "Bedrock Edition"},
                {id: "JAVA", label: "Java Edition"}
            ]);
        }
    } finally {
        await rm(directory, {recursive: true, force: true});
    }
});

it("recognizes the legacy Java Anvil version and rejects a truncated metadata file", async () => {
    const directory = await mkdtemp(join(tmpdir(), "fast-chunk-legacy-"));
    const level = join(directory, "level.dat");
    try {
        // Compound root, containing the integer version = 19133.
        const nbt = Buffer.from([10, 0, 0, 3, 0, 7, ...Buffer.from("version"), 0, 0, 74, 189, 0]);
        await writeFile(level, gzipSync(nbt));
        assert.equal((await detectWorldVersion(level)).input.id, "JAVA_1_8_8");

        await writeFile(level, gzipSync(nbt.subarray(0, -2)));
        assert.equal(await detectWorldVersion(level), null);
    } finally {
        await rm(directory, {recursive: true, force: true});
    }
});

it("reads Java Anvil chunks with each supported compression type", async () => {
    const directory = await mkdtemp(join(tmpdir(), "fast-chunk-anvil-"));
    const region = join(directory, "r.-1.-1.mca");
    const plain = Buffer.concat([
        Buffer.from("0a00000800046e616d65000a666173742d6368756e6b0800056c6576656c0190", "hex"),
        Buffer.from("data".repeat(100)),
        Buffer.of(0)
    ]);
    // Generated with Chunker's Tag.writeLZ4JavaNBT for the compound above.
    const javaLz4 = Buffer.from(
        "4c5a34426c6f636b2630000000b1010000ff119a0aff150a00000800046e616d65000a666173742d6368756e6b0800056c6576656c0190646174610400ff765064617461004c5a34426c6f636b16000000000000000000000000",
        "hex"
    );
    const location = 31 + 32 * 31; // World chunk (-1, -1) within its region.
    const contents = Buffer.alloc(3 * 4096);
    contents.writeUInt32BE((2 << 8) | 1, location * 4);

    async function readChunk(type, payload, external = false) {
        contents.writeUInt32BE(external ? 1 : payload.length + 1, 8192);
        contents[8196] = external ? 0x80 | type : type;
        if (external) {
            await writeFile(join(directory, "c.-1.-1.mcc"), payload);
        } else {
            payload.copy(contents, 8197);
        }
        await writeFile(region, contents);
        return (await exec(native, ["anvil-chunk", region, "-1", "-1"], {encoding: "buffer"})).stdout;
    }

    try {
        assert.deepEqual(await readChunk(1, gzipSync(plain)), plain);
        assert.deepEqual(await readChunk(2, deflateSync(plain)), plain);
        assert.deepEqual(await readChunk(3, plain), plain);
        assert.deepEqual(await readChunk(4, javaLz4), plain);
        assert.deepEqual(await readChunk(4, javaLz4, true), plain);

        await assert.rejects(() => exec(native, ["anvil-chunk", region, "-2", "-1"]), {code: 2});
        const corrupt = Buffer.from(javaLz4);
        corrupt[17] ^= 0xFF;
        await assert.rejects(() => readChunk(4, corrupt), /Invalid Java LZ4 block checksum/);
    } finally {
        await rm(directory, {recursive: true, force: true});
    }
});

it("extracts a real Java chunk with the same NBT bytes as Node's zlib decoder", async () => {
    const directory = await mkdtemp(join(tmpdir(), "fast-chunk-anvil-world-"));
    const filename = "r.0.0.mca";
    const region = join(directory, filename);
    try {
        const zip = await JSZip.loadAsync(await readFile(new URL("JAVA_1_19_4.zip", worlds)));
        const contents = await zip.file("region/" + filename).async("nodebuffer");
        await writeFile(region, contents);

        const offset = (contents.readUInt32BE(0) >>> 8) * 4096;
        const length = contents.readUInt32BE(offset);
        const expected = inflateSync(contents.subarray(offset + 5, offset + 4 + length));
        const result = await exec(native, ["anvil-chunk", region, "0", "0"], {encoding: "buffer"});
        assert.deepEqual(result.stdout, expected);
    } finally {
        await rm(directory, {recursive: true, force: true});
    }
});
