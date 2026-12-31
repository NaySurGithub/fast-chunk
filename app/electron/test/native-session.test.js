import assert from "node:assert/strict";
import {mkdtemp, mkdir, rm, writeFile} from "node:fs/promises";
import {registerHooks} from "node:module";
import {tmpdir} from "node:os";
import {join} from "node:path";
import {test} from "node:test";

const testState = Symbol.for("fast-chunk.native-session-test");
const temp = await mkdtemp(join(tmpdir(), "fast-chunk-session-"));
const state = globalThis[testState] = {temp};
const dataModule = source => ({url: "data:text/javascript," + encodeURIComponent(source), shortCircuit: true});
const stateAccess = 'globalThis[Symbol.for("fast-chunk.native-session-test")]';
const hook = registerHooks({
    resolve(specifier, context, next) {
        if (!context.parentURL?.endsWith("/electron/src/session.js")) return next(specifier, context);
        switch (specifier) {
            case "electron":
                return dataModule(`export const app = {getPath: () => ${stateAccess}.temp};`);
            case "electron-dl":
                return dataModule("export const download = () => {};");
            case "electron-log":
                return dataModule("export default {error() {}, info() {}, log() {}};");
            case "./native.js":
                return dataModule(`
                    export {canConvertNative, detectWorldVersion, extractZip} from ${JSON.stringify(new URL("../src/native.js", import.meta.url).href)};
                    export const writeWorldSettings = (...args) => ${stateAccess}.writeWorldSettings(...args);
                    export const writeWorldPreview = (...args) => ${stateAccess}.writeWorldPreview(...args);
                    export const unpackSchematic = (...args) => ${stateAccess}.unpackSchematic(...args);
                    export const convertNative = (...args) => ${stateAccess}.convertNative(...args);
                    export const zipRecursive = (...args) => ${stateAccess}.zipRecursive(...args);
                `);
            default:
                return next(specifier, context);
        }
    }
});
const {Session} = await import("../src/session.js");
hook.deregister();

const outputType = "BEDROCK_R20_80";

test.after(async () => {
    delete globalThis[testState];
    await rm(temp, {recursive: true, force: true});
});

function createSession(id) {
    const messages = [];
    const java = [];
    const session = new Session(new Map(), id, {}, {
        ipc: {removeAllListeners() {}},
        send(_channel, raw) {
            const event = JSON.parse(raw);
            if (event.type === "message") messages.push(JSON.parse(event.data));
        }
    }, "");
    session.sendToProcess = (request, finish) => java.push({request, finish});
    return {session, messages, java};
}

for (const name of ["My build.SCHEM", "Old build.schematic"]) test(`the desktop unpacks ${name} and treats it as a world`, async () => {
    const {session, java, messages} = createSession(name);
    const file = join(temp, name);
    const world = join(temp, "chunker-electron", name, "input");
    await writeFile(file, "schematic");
    state.unpackSchematic = async (input, output) => {
        assert.deepEqual([input, output], [file, world]);
        return {height: 300};
    };

    await session.selectWorld(file, "select");
    const selection = await java[0].finish({output: {input: {id: "JAVA_1_19_4"}}});
    assert.equal(selection.output.schematic, true);
    await session.generateSettings("settings");
    await session.generatePreview("preview");
    await session.convertWorld("JAVA_1_19_4", "convert", {editing: true});
    assert.deepEqual(java.map(({request}) => [request.type, request.inputPath]),
        ["detect_version", "settings", "preview", "convert"].map(type => [type, world]));
    assert.equal(java[3].request.copyNbt, false);

    state.convertNative = async request => {
        assert.equal(request.inputPath, world);
        await mkdir(request.outputPath);
        return {missingIdentifiers: []};
    };
    state.zipRecursive = async (_input, output) => writeFile(output, "world");
    await session.convertWorld(outputType, "bedrock", {});
    assert.equal(messages.at(-1).type, "response");
    for (const version of ["JAVA_1_12_2", "BEDROCK_R17"]) {
        await session.convertWorld(version, version, {});
        assert.match(messages.at(-1).error, /300 blocks high/);
    }
    assert.equal(java.length, 4);
    await session.close();
});

test("a Java world gets its settings and preview without starting Java", async () => {
    const {session, messages, java} = createSession("native-steps");
    session._nativeInput = true;
    state.writeWorldSettings = async (_world, output) => writeFile(join(output, "data.json"),
        '{"maps":[],"dimensions":{"minecraft:overworld":[[0,0]]},"settings":{"Misc":[]}}');
    state.writeWorldPreview = async (_world, output, progress) => {
        progress(0.5);
        await writeFile(join(output, "map.bin"), "map");
    };
    await session.generateSettings("settings");
    await session.generatePreview("preview");
    assert.deepEqual(java, []);
    assert.deepEqual(messages, [
        {type: "response", requestId: "settings", output: {maps: [], dimensions: ["minecraft:overworld"], settings: {Misc: []}}},
        {requestId: "preview", type: "progress", percentage: 0.5, continue: true},
        {type: "response", requestId: "preview", output: Buffer.from("map").toString("base64")}
    ]);

    state.writeWorldPreview = async () => {
        throw new Error("Unsupported");
    };
    await session.generatePreview("fallback");
    assert.equal(java[0].request.type, "preview");
    await session.close();
});

test("an unreadable schematic reports the reason", async () => {
    const {session, java, messages} = createSession("unreadable");
    const file = join(temp, "Broken.schem");
    await writeFile(file, "schematic");
    state.unpackSchematic = async () => {
        throw new Error("The schematic file is truncated");
    };
    await session.selectWorld(file, "select");
    assert.deepEqual(java, []);
    assert.equal(messages.at(-1).error, "Could not read Broken.schem: The schematic file is truncated");
    await session.close();
});

test("the desktop conversion uses native output and returns the usual download and diagnostics", async () => {
    const {session, messages, java} = createSession("native");
    // Match the request sent by the normal processing screen when nothing was changed.
    session._worldSettings = {};
    session._worldSettings = {Difficulty: 3, LevelName: "Native world"};
    session._blockMappings = {identifiers: [{old_identifier: "minecraft:dirt", new_identifier: "minecraft:diamond_block"}]};
    session._customDimensions = {dimensions: []};
    session._dimensionMappings = {"minecraft:overworld": "minecraft:overworld"};
    session._pruningSettings = {configs: {}};
    session._blockMappings = {identifiers: []};
    session._biomeMappings = {};
    const missingIdentifiers = [{type: "ENTITY", identifier: "entity: COW", value: "COW"}];
    state.convertNative = async (request, _signal, onCompacting) => {
        assert.equal(request.outputType, outputType);
        assert.equal(request.skipMaps, true);
        await mkdir(request.outputPath);
        onCompacting();
        return {missingIdentifiers};
    };
    state.zipRecursive = async (_input, output) => writeFile(output, "world");

    await session.cancelTask("before");
    await session.convertWorld(outputType, "convert", {mapConversion: false});

    assert.deepEqual(java, []);
    assert.deepEqual(messages[0], {type: "response", requestId: "before", output: true});
    assert.ok(messages.some(message => message.name === "Compacting output" && message.continue));
    assert.deepEqual(messages.at(-1), {
        type: "response", requestId: "convert",
        output: {missingIdentifiers, download: "session://native/output.mcworld"}
    });
    await session.close();
});

test("advanced world settings keep the desktop request on the native path", async () => {
    const {session, messages, java} = createSession("remap");
    session._worldSettings = {Difficulty: 3, LevelName: "Native world"};
    session._blockMappings = {identifiers: [{old_identifier: "minecraft:dirt", new_identifier: "minecraft:diamond_block"}]};
    session._customDimensions = {dimensions: [{identifier: "example:sky", biomeHeight: 24}]};
    session._dimensionMappings = {"minecraft:overworld": "example:sky"};
    session._biomeMappings = {"minecraft:plains": "minecraft:hell"};
    session._pruningSettings = {configs: {"minecraft:overworld": {
        include: true, regions: [{minChunkX: -4, minChunkZ: -4, maxChunkX: 4, maxChunkZ: 4}]
    }}};
    state.convertNative = async request => {
        assert.deepEqual(request.customDimensions, session._customDimensions);
        assert.deepEqual(request.inputToOutputDimension, session._dimensionMappings);
        assert.deepEqual(request.biomeMappings, session._biomeMappings);
        assert.deepEqual(request.nbtSettings, session._worldSettings);
        assert.deepEqual(request.mappings, session._blockMappings);
        assert.deepEqual(request.pruningList, session._pruningSettings);
        await mkdir(request.outputPath);
        return {missingIdentifiers: []};
    };
    state.zipRecursive = async (_input, output) => writeFile(output, "world");

    await session.convertWorld(outputType, "remap", {});

    assert.deepEqual(java, []);
    assert.equal(messages.at(-1).output.download, "session://remap/output.mcworld");
    await session.close();
});

test("incompatible native input is handed back to the existing Java request", async () => {
    const {session, messages, java} = createSession("fallback");
    let attempts = 0;
    state.convertNative = async () => {
        attempts++;
        throw new Error("Missing native item diagnostics");
    };

    await session.convertWorld(outputType, "convert", {});
    assert.equal(java.length, 1);
    assert.equal(java[0].request.requestId, "convert");
    assert.equal(messages.some(message => message.type === "error"), false);

    session._blockMappings = {items: [{old_identifier: "minecraft:apple", new_identifier: "minecraft:golden_apple"}]};
    await session.convertWorld(outputType, "edited", {});
    assert.equal(attempts, 2, "Native attempts to convert supported mappings before compatibility fallback");
    assert.equal(java.length, 2);
    assert.deepEqual(java[1].request.mappings, session._blockMappings);
    await session.close();
});

test("cancelling waits for the native conversion and never retries it with Java", async () => {
    const {session, messages, java} = createSession("cancel");
    let ready;
    const started = new Promise(resolve => ready = resolve);
    state.convertNative = async (_request, signal) => {
        ready();
        return new Promise((_, reject) => {
            signal.addEventListener("abort", () => reject(signal.reason), {once: true});
        });
    };
    const conversion = session.convertWorld(outputType, "convert", {});
    await started;
    await session.cancelTask("cancel");
    await conversion;

    assert.deepEqual(java, []);
    assert.deepEqual(messages.slice(-2), [
        {requestId: "convert", type: "error", cancelled: true, error: "The process was cancelled"},
        {requestId: "cancel", type: "response", output: true}
    ]);
    await session.close();
});
