import {spawn} from "node:child_process";
import {randomUUID} from "node:crypto";
import {mkdtemp, rename, rm} from "node:fs/promises";
import path from "node:path";
import {createInterface} from "node:readline";
import {fileURLToPath} from "node:url";

const binary = process.platform === "win32" ? "fast-chunk-native.exe" : "fast-chunk-native";
const directory = process.versions.electron && !process.defaultApp
    ? path.join(process.resourcesPath, "native")
    : fileURLToPath(new URL("../../../native/build/package/", import.meta.url));

function runNative(args, signal, onLine) {
    return new Promise((resolve, reject) => {
        const child = spawn(path.join(directory, binary), args, {
            stdio: ["ignore", "pipe", "pipe"],
            windowsHide: true,
            signal
        });
        let error;
        let stderr = "";
        child.stderr.setEncoding("utf8");
        child.stderr.on("data", data => stderr += data);
        child.on("error", err => error = err);

        const lines = createInterface({input: child.stdout});
        if (onLine) lines.on("line", onLine);
        child.on("close", (code, terminationSignal) => {
            if (error) {
                reject(error);
            } else if (code === 0 || code === 2) {
                resolve(code);
            } else {
                reject(new Error(stderr.trim() || `Native process exited with ${terminationSignal ?? code}`));
            }
        });
    });
}

export async function detectWorldVersion(levelDat, signal) {
    let output;
    const result = await runNative(["detect", levelDat], signal, line => output = line);
    return result === 0 ? JSON.parse(output) : null;
}

export async function extractZip(inputPath, outputPath, progressCallback, signal) {
    const progress = progressCallback ? line => progressCallback(Number(line) / 100) : undefined;
    const result = await runNative(["extract", inputPath, outputPath], signal, progress);
    if (result === 2) {
        throw Object.assign(new Error("Provided file does not contain a Minecraft world."), {reason: "NO_WORLD"});
    }
}

// Write data.json with the settings and dimensions of a Java world.
export async function writeWorldSettings(worldPath, outputPath, signal) {
    await runNative(["settings", worldPath, outputPath], signal);
}

// Draw the map of a Java world.
export async function writeWorldPreview(worldPath, outputPath, progressCallback, signal) {
    await runNative(["preview", worldPath, outputPath], signal, line => progressCallback(Number(line) / 100));
}

// Unpack a .schem or .schematic file into a Java world directory.
export async function unpackSchematic(inputPath, worldPath, signal) {
    let output;
    await runNative(["schematic", inputPath, worldPath], signal, line => output = line);
    return JSON.parse(output);
}

export function canConvertNative(request) {
    return /^BEDROCK_(?:R|1_)\d+(?:_\d+)*$/.test(request.outputType) && !request.copyNbt;
}

export async function convertNative(request, signal, onCompacting) {
    signal.throwIfAborted();
    const settings = {
        mapConversion: !request.skipMaps,
        lootTableConversion: !request.skipLootTables,
        itemConversion: !request.skipItemConversion,
        blockConnections: !request.skipBlockConnections,
        customIdentifiers: request.customIdentifiers,
        discardEmptyChunks: request.discardEmptyChunks,
        enableCompact: request.enableCompact,
        dimensionMappings: request.inputToOutputDimension,
        biomeMappings: request.biomeMappings,
        pruning: request.pruningList,
        customDimensions: request.customDimensions,
        worldSettings: request.nbtSettings,
        blockMappings: request.mappings
    };
    const staging = await mkdtemp(request.outputPath + "-native-");
    try {
        const world = path.join(staging, "world");
        let line;
        const result = await runNative(["java-bedrock-profile", path.join(directory, "conversion-tables.bin"),
            request.inputPath, request.outputType, world, JSON.stringify(settings)], signal, data => {
            if (data === "Compacting output") {
                if (!signal.aborted) onCompacting?.();
            } else {
                line = data;
            }
        });
        signal.throwIfAborted();
        if (result === 2) return null;
        const output = JSON.parse(line);
        if (!Array.isArray(output.missingIdentifiers)) throw new Error("Invalid native conversion report");
        await rename(world, request.outputPath);
        return output;
    } finally {
        await rm(staging, {recursive: true, force: true});
    }
}

export async function zipRecursive(inputPath, outputPath, signal) {
    const temporaryPath = outputPath + "." + randomUUID() + ".tmp";
    try {
        await runNative(["pack", inputPath, temporaryPath], signal);
        await rename(temporaryPath, outputPath);
    } finally {
        await rm(temporaryPath, {force: true});
    }
}
