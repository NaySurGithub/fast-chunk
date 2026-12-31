import {spawn} from "child_process"
import {createInterface} from "node:readline"
import {freemem, totalmem} from "os"
import {app} from "electron"
import path from "path"
import fs from "fs-extra"
import {copyRecursive, countFiles, detectArchiveType, extractTar} from "./util.js";
import {canConvertNative, convertNative, detectWorldVersion, extractZip, unpackSchematic, writeWorldPreview, writeWorldSettings, zipRecursive} from "./native.js";
import {download} from "electron-dl";
import log from "electron-log";

export class Session {
    _sessions = null;
    _sessionID = null;
    _window = null;
    _webContents = null;
    _connected = true;
    _closePromise = null;
    _nativeAbort = new AbortController();
    _nativeTasks = new Set();
    _nativeConversion = null;
    _schematic = null;
    _nativeInput = false;

    // Paths
    _sessionPath = null;
    _process = null;
    _javaOptions = "";

    // Settings
    _worldSettings = null;
    _pruningSettings = null;
    _finalName = null;
    _dimensionMappings = null;
    _blockMappings = null;
    _biomeMappings = null;
    _customDimensions = null;

    // Handlers
    _asyncResponseMappers = {};

    // Constructor
    constructor(sessions, sessionID, window, webContents, javaOptions) {
        this._sessions = sessions;
        this._sessionID = sessionID;
        this._window = window;
        this._webContents = webContents;
        this._javaOptions = javaOptions;

        // Save the session
        sessions.set(sessionID, this);

        // Setup output path
        this._sessionPath = path.join(app.getPath("temp"), "chunker-electron", this._sessionID);
        fs.mkdirSync(this._sessionPath, {recursive: true});
    }

    startProcess() {
        let javaOptions = this._javaOptions;

        // Create the backing process
        let executable = process.env.DEV_CLI_EXECUTABLE;

        // Find the right file to use (also do this if the ENV is a path)
        if (!executable || executable.endsWith("/")) {
            let cliDirectory = executable ?? path.join(path.dirname(app.getAppPath()), "chunker-cli");

            // If the cli directory isn't found, try using .app on the end
            if (!fs.existsSync(cliDirectory) && fs.existsSync(cliDirectory + ".app")) {
                cliDirectory = path.join(cliDirectory + ".app", "Contents", "MacOS");
            }

            // Use the bin directory if it's present for the executable
            if (fs.existsSync(path.join(cliDirectory, "bin"))) {
                cliDirectory = path.join(cliDirectory, "bin");
            }

            // Find the executable for this platform
            let files = fs.readdirSync(cliDirectory, {withFileTypes: true})
                .filter(file => file.isFile() && file.name.startsWith("chunker-cli") && !file.name.endsWith(".ico") && !file.name.endsWith("-unshaded.jar"));

            // Close if there is no executable (this is a packaging issue)
            if (files.length === 0) {
                throw new Error("chunker-cli executable is missing!");
            }
            executable = path.join(cliDirectory, files[0].name);
        }

        // Attach JVM options (calculate memory if not set)
        if (javaOptions.indexOf("-Xm") === -1) {
            let maximumMB;
            if (process.platform !== "darwin") {
                // Use 75% of available memory (but ensure there is at least 1024MB free for the system)
                const freeMemoryMB = freemem() / (1024 * 1024);
                const desiredMB = freeMemoryMB * 0.75;

                // Ensure we leave at least 1GB free in memory for the system
                const reservedMB = 1024;

                // Ensure the VM gets at least 512MB of ram
                const requiredMB = 512;
                maximumMB = Math.max(Math.min(freeMemoryMB - reservedMB, desiredMB), requiredMB);
            } else {
                // Use 75% of total memory (but ensure there is 4096MB free for the system on mac)
                // Note: This is because on MacOS freemem() can be lower due to file caching etc
                const totalMemoryMB = totalmem() / (1024 * 1024);

                // Ensure the VM gets at least 512MB of ram
                const requiredMB = 512;
                maximumMB = Math.max(Math.min(totalMemoryMB - 4096, totalMemoryMB * 0.75), requiredMB);
            }

            let generatedOptions = "-Xmx" + Math.floor(maximumMB) + "M";
            javaOptions = javaOptions + (javaOptions.length > 0 ? " " : "") + generatedOptions;
        }

        // Execute as process or a jar
        if (executable.endsWith(".jar")) {
            this._process = spawn("java", ["-jar", executable, "messenger"], {
                env: {
                    ...process.env,
                    _JAVA_OPTIONS: javaOptions
                }
            });
        } else {
            // The compiled engine takes its memory settings and properties as arguments
            const options = javaOptions.split(/\s+/).filter(option => /^-(Xm[nsx]\d|D)/.test(option));
            this._process = spawn(executable, [...options, "messenger"], {windowsHide: true});
        }

        const lines = createInterface({input: this._process.stdout});
        lines.on("line", async (line) => {
            if (line.length === 0) return;
            log.debug("Process output: ", line.trim());
            try {
                let obj = JSON.parse(line);
                if (obj.type === "progress" || obj.type === "progress_state") {
                    obj.continue = true;
                } else {
                    const mapper = this._asyncResponseMappers[obj.requestId];
                    delete this._asyncResponseMappers[obj.requestId];
                    if (obj.type === "response" && mapper) {
                        obj = await mapper(obj);
                    }
                }
                this.sendMessage(obj);
            } catch (e) {
                log.error("Failed to process output from process", e);
            }
        });
        this._process.stderr.on("data", (data) => {
            let value = data.toString().trim();

            // Ensure the JVM indicating what options it has is info and not an error
            if (value.startsWith("Picked up")) {
                log.info(`Info from process: ${value}`)
            } else {
                log.error(`Error from process: ${value}`)
            }
        });
        this._process.on("error", error => {
            log.error("Failed to start conversion process", error);
            this.close(-100).catch(e => log.error("Failed to close process", e));
        });
        this._process.on("close", (code) => {
            // Close the session
            log.debug("Process exited with error code", code)
            this.close(code).catch((e) => log.error("Failed to close process", e));
        });

    }

    close(errorCode) {
        if (!this._connected) return Promise.resolve(); // Don't close twice

        // Run the close code inside a promise, so it can be monitored
        this._closePromise = (async () => {
            // Send the close message
            this.sendRaw({type: "close", code: errorCode});

            // Mark as not connected
            this._connected = false;

            // Remove our message listener
            this._webContents.ipc.removeAllListeners("message-" + this._sessionID);

            // Stop the process
            if (this._process) {
                this._process.kill();
            }

            // Call onClose
            await this.onClose(errorCode);
        })();

        // Return the promise
        return this._closePromise;
    }

    sendToProcess(obj, asyncResponseMapper) {
        if (!this._connected) return;
        try {
            if (!this._process) this.startProcess();
        } catch (e) {
            log.error("Failed to start conversion process", e);
            this.sendMessage({requestId: obj.requestId, type: "error", error: e.message});
            return;
        }

        // Save the response mapper (used to mutate the response)
        if (obj.requestId && asyncResponseMapper) {
            this._asyncResponseMappers[obj.requestId] = asyncResponseMapper;
        }

        // Write the request
        log.debug("Writing to process ", JSON.stringify(obj) + "\n")
        this._process.stdin.write(JSON.stringify(obj) + "\n");
    }

    sendMessage(obj) {
        this.sendRaw({type: "message", data: JSON.stringify(obj)});
    }

    sendRaw(obj) {
        if (!this._connected) return; // Don't send
        this._webContents.send("message-" + this._sessionID, JSON.stringify(obj));
    }

    async onEvent(event) {
        if (!this._connected) return; // Don't handle if not connected
        switch (event.type) {
            case "close":
                // Handle close
                await this.close(event.code);
                break;
            case "message":
                await this.onMessage(JSON.parse(event.data));
                break;
        }
    }

    async runNativeOperation(operation) {
        const task = operation(this._nativeAbort.signal);
        this._nativeTasks.add(task);
        try {
            return await task;
        } finally {
            this._nativeTasks.delete(task);
        }
    }

    async onClose(errorCode) {
        this._nativeAbort.abort();
        await Promise.allSettled(this._nativeTasks);
        // Remove output
        if (this._sessionPath) {
            log.log("Deleting session data: ", this._sessionID);
            await fs.rm(this._sessionPath, {recursive: true, force: true});
        }

        // Remove the session
        this._sessions.delete(this._sessionID);
    }

    async onMessage(data) {
        switch (data.type) {
            case "flow":
                await this.onFlow(data);
                break;
            case "settings":
                await this.onSettings(data);
                break;
            case "mappings":
                await this.onMappings(data);
                break;
            default:
                log.log("Unhandled message type ", data.type, ", full message: ", data);
                break;
        }
    }

    async onFlow(data) {
        switch (data.method) {
            case "cancel":
                await this.cancelTask(data.requestId);
                break;
            case "save":
                await this.save(data.url, data.requestId);
                break;
            case "select_world":
                await this.selectWorld(data.path, data.requestId);
                break;
            case "generate_settings":
                await this.generateSettings(data.requestId);
                break;
            case "generate_preview":
                await this.generatePreview(data.requestId);
                break;
            case "convert":
                await this.convertWorld(data.outputType, data.requestId, data);
                break;
            case "get_biomes":
                this.getBiomes(data.outputType, data.requestId);
                break;
            default:
                log.log("Unhandled flow message ", data.method, ", full message: ", data);
                break;
        }
    }

    async save(url, requestId) {
        let responded = false;
        try {
            await download(this._window, url, {
                saveAs: true,
                onProgress: progress => {
                    if (isNaN(progress.percent)) return;

                    this.sendMessage({
                        requestId: requestId,
                        type: "progress",
                        percentage: progress.percent,
                        continue: true
                    });
                },
                onCancel: item => {
                    if (!responded) {
                        this.sendMessage({
                            requestId: requestId,
                            type: "error",
                            error: "Saving was cancelled."
                        });
                        responded = true;
                    }
                },
                onCompleted: completed => {
                    // Reply with success
                    if (!responded) {
                        this.sendMessage({requestId: requestId, type: "response"});
                        responded = true;
                    }
                }
            });
        } catch (e) {
            log.info("Saving failed", e);

            // Ensure we only response once
            if (!responded) {
                this.sendMessage({
                    requestId: requestId,
                    type: "error",
                    error: "Failed to save file.",
                    stackTrace: e.stack.toString() + "\n"
                });
                responded = true;
            }
        }
    }

    async onSettings(data) {
        switch (data.method) {
            case "set_world_settings":
                this._worldSettings = data.settings;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
            case "set_pruning_settings":
                this._pruningSettings = data.settings;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
            case "set_dimension_registry":
                this._customDimensions = data.dimensions;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
            case "set_output_name":
                this._finalName = data.name;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
        }
    }

    async onMappings(data) {
        switch (data.method) {
            case "set_block_mappings":
                this._blockMappings = data.mappings;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
            case "set_dimension_mappings":
                this._dimensionMappings = data.dimensions;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
            case "set_biome_mappings":
                this._biomeMappings = data.biomes;

                // Reply with success
                this.sendMessage({requestId: data.requestId, type: "response"});
                break;
        }
    }

    getBiomes(outputType, requestId) {
        this.sendToProcess({
            type: "biomes",
            requestId: requestId,
            inputPath: this.inputPath,
            outputType: outputType
        });
    }

    async cancelTask(requestId) {
        const conversion = this._nativeConversion;
        if (conversion) {
            conversion.controller.abort();
            await conversion.done.catch(() => {});
        }
        if (!this._process) {
            this.sendMessage({type: "response", requestId, output: true});
            return;
        }
        let request = {
            type: "kill",
            requestId: requestId,
            anonymousId: this._sessionID
        }
        this.sendToProcess(request);
    }

    get inputPath() {
        return path.join(this._sessionPath, "input");
    }

    async selectWorld(inputPath, requestId) {
        // Create the input directory
        let worldInputPath = this.inputPath;
        await fs.mkdir(worldInputPath);

        // Copy / Extract the world (if it's an archive)
        let pathStat;
        let archiveType;
        this._schematic = null;
        this._nativeInput = false;
        let isSchematic = false;
        try {
            pathStat = await fs.stat(inputPath);
            isSchematic = pathStat.isFile() && [".schem", ".schematic"].includes(path.extname(inputPath).toLowerCase());
            if (pathStat.isFile() && !isSchematic) {
                archiveType = await detectArchiveType(inputPath);
            }
        } catch (e) {
            log.error("Failed to read input", e);

            // Reply with error
            this.sendMessage({
                requestId: requestId,
                type: "error",
                error: "Failed to open selected file, please ensure you don't have it open anywhere else.",
                stackTrace: e.stack.toString() + "\n"
            });
            return;
        }
        if (isSchematic) {
            // The build becomes an ordinary Java world, so every later step handles it like any other input.
            this.sendMessage({requestId, type: "progress_state", percentage: 0.999, animated: true, continue: true});
            try {
                this._schematic = await this.runNativeOperation(signal => unpackSchematic(inputPath, worldInputPath, signal));
            } catch (e) {
                if (!this._connected) return;
                log.error("Failed to unpack schematic", e);
                this.sendMessage({
                    requestId: requestId,
                    type: "error",
                    error: "Could not read " + path.basename(inputPath) + ": " + e.message,
                    stackTrace: e.stack.toString() + "\n"
                });
                return;
            }
        } else if (pathStat.isFile() && archiveType === "zip") {
            // Extract zip (also .mcworld / .mctemplate)
            let lastProgress = 0;
            try {
                await this.runNativeOperation(signal => extractZip(inputPath, worldInputPath, (progress) => {
                    // Only update the client if the progress differs by 1%
                    if (progress - lastProgress > 0.01) {
                        this.sendMessage({
                            requestId: requestId,
                            type: "progress",
                            percentage: progress,
                            continue: true
                        });
                        lastProgress = progress;
                    }
                }, signal));
            } catch (e) {
                // The archive didn't contain a Minecraft world
                if (e.reason === "NO_WORLD") {
                    this.sendMessage({
                        requestId: requestId,
                        type: "error",
                        error: "Provided file does not contain a Minecraft world."
                    });
                    return;
                }

                log.error("Failed to read input zip", e);

                // Reply with error
                this.sendMessage({
                    requestId: requestId,
                    type: "error",
                    error: "Failed to open selected file, please ensure you don't have it open anywhere else.",
                    stackTrace: e.stack.toString() + "\n"
                });
                return;
            }
        } else if (pathStat.isFile()) {
            // Unsupported archive type
            log.error("Unsupported archive", inputPath);

            // Reply with error
            this.sendMessage({
                requestId: requestId,
                type: "error",
                error: "Provided file is not a supported archive."
            });
            return;
        } else if (pathStat.isDirectory()) {
            // Copy files to the output path
            let totalFiles = await countFiles(inputPath);
            let filesCopied = 0;
            let lastProgress = 0;
            try {
                await copyRecursive(inputPath, worldInputPath, (file) => {
                    // Update progress
                    filesCopied++;
                    let progress = filesCopied / totalFiles;

                    // Only update the client if the progress differs by 1%
                    if (progress - lastProgress > 0.01) {
                        // Update client
                        this.sendMessage({
                            requestId: requestId,
                            type: "progress",
                            percentage: progress,
                            continue: true
                        });
                        lastProgress = progress;
                    }
                });
            } catch (e) {
                log.error("Failed to read input directory", e);

                // Reply with error
                this.sendMessage({
                    requestId: requestId,
                    type: "error",
                    error: "Failed to open selected folder, please ensure you don't have it open anywhere else.",
                    stackTrace: e.stack.toString() + "\n"
                });
                return;
            }
        } else {
            // Failed
            log.error("Failed to find input", inputPath);

            // Reply with error
            this.sendMessage({
                requestId: requestId,
                type: "error",
                error: "Failed to find input world."
            });
            return;
        }

        // Tell the user that we're detecting the world
        this.sendMessage({
            requestId: requestId,
            type: "progress_state",
            percentage: 0.999,
            animated: true,
            continue: true
        });

        // Create the detect version request
        let request = {
            type: "detect_version",
            requestId: requestId,
            anonymousId: this._sessionID,
            inputPath: this.inputPath
        }

        // Load preloaded data
        let preloaded_settings = {};

        // Loop through each file ending in .chunker.json
        let files = await fs.readdir(worldInputPath, {withFileTypes: true});
        for (let file of files) {
            if (file.isFile() && file.name.endsWith(".chunker.json")) {
                // Read the file
                try {
                    let contents = await fs.readFile(path.join(worldInputPath, file.name), {encoding: "utf8"});
                    preloaded_settings[file.name.replace(".chunker.json", "")] = JSON.parse(contents);
                } catch (err) {
                    // Reply with error
                    this.sendMessage({
                        requestId: requestId,
                        type: "error",
                        error: "Failed to parse " + file.name + " as preloaded data.",
                        stackTrace: err.stack.toString() + "\n"
                    });
                    return;
                }
            }
        }

        const versionResponse = (version) => ({
            type: "response",
            requestId: requestId,
            output: {
                version: version,
                preloaded_settings: preloaded_settings,
                schematic: Boolean(this._schematic),
                session: this._sessionID
            }
        });

        try {
            const version = await this.runNativeOperation(signal =>
                detectWorldVersion(path.join(worldInputPath, "level.dat"), signal));
            if (version) {
                this._nativeInput = version.input.id.startsWith("JAVA");
                this.sendMessage(versionResponse(version));
                return;
            }
        } catch (e) {
            if (!this._connected) return;
            log.error("Native format detection failed", e);
        }

        // Keep the reference reader available when the native parser cannot decode level.dat.
        this.sendToProcess(request, response => versionResponse(response.output));
    }

    async generateSettings(requestId) {
        let worldInputPath = this.inputPath;
        let settingsOutputPath = path.join(this._sessionPath, "settings");

        // Ensure the world directory doesn't exist
        await fs.rm(settingsOutputPath, {recursive: true, force: true});

        // Make the directory for output
        await fs.mkdir(settingsOutputPath);

        const finish = async (response) => {
            let data = await fs.readFile(path.join(settingsOutputPath, "data.json"));
            Object.assign(response.output, JSON.parse(data.toString()));

            // Sort maps by ID
            response.output.maps.sort((a, b) => a.id - b.id);

            // Only provide dimension names for dimensions
            response.output.dimensions = Object.keys(response.output.dimensions);
            return response;
        };
        if (await this.runNativeStep(requestId, finish, signal =>
            writeWorldSettings(worldInputPath, settingsOutputPath, signal))) return;

        let request = {
            type: "settings",
            requestId: requestId,
            anonymousId: this._sessionID,
            inputPath: worldInputPath,
            outputPath: settingsOutputPath
        }

        // Send the generate settings request
        this.sendToProcess(request, async (response) =>
            response.type === "response" ? await finish(response) : response); // Forward errors
    }

    // Run a step for a Java world without the compatibility engine. Returns false if that engine has to do it.
    async runNativeStep(requestId, finish, operation) {
        if (!this._nativeInput) return false;
        let response;
        try {
            await this.runNativeOperation(operation);
            response = await finish({type: "response", requestId, output: {}});
        } catch (e) {
            if (!this._connected) return true;
            log.info("The compatibility engine will read this world", e.message);
            return false;
        }
        this.sendMessage(response);
        return true;
    }

    async generatePreview(requestId) {
        let worldInputPath = this.inputPath;
        let previewOutputPath = path.join(this._sessionPath, "preview");

        // Ensure the preview directory doesn't exist
        await fs.rm(previewOutputPath, {recursive: true, force: true});

        // Make the directory for output
        await fs.mkdir(previewOutputPath);

        const finish = async (response) => {
            // Use the base64 of the map.bin for output
            response.output = (await fs.readFile(path.join(previewOutputPath, "map.bin"))).toString("base64");
            return response;
        };
        if (await this.runNativeStep(requestId, finish, signal => writeWorldPreview(worldInputPath, previewOutputPath,
            percentage => this.sendMessage({requestId, type: "progress", percentage, continue: true}), signal))) return;

        // Process request
        let request = {
            type: "preview",
            requestId: requestId,
            anonymousId: this._sessionID,
            inputPath: worldInputPath,
            outputPath: previewOutputPath
        }

        // Send the preview request
        this.sendToProcess(request, finish);
    }

    async convertWorld(outputType, requestId, data) {
        if (this._nativeConversion) {
            this.sendMessage({requestId, type: "error", error: "A conversion is already running."});
            return;
        }
        const release = outputType.match(/^(?:JAVA_1_|BEDROCK_(?:R|1_))(\d+)/);
        if (this._schematic?.height > 256 && release && Number(release[1]) < 18) {
            this.sendMessage({
                requestId, type: "error",
                error: `This build is ${this._schematic.height} blocks high. Choose version 1.18 or newer to fit it.`
            });
            return;
        }
        let worldInputPath = this.inputPath;
        let worldOutputPath = path.join(this._sessionPath, "output");
        let copyNbt = !this._schematic && data.hasOwnProperty("editing") && data["editing"];

        // Process request
        let request = {
            type: "convert",
            requestId: requestId,
            anonymousId: this._sessionID,
            inputPath: worldInputPath,
            outputPath: worldOutputPath,
            outputType: outputType,
            customDimensions: this._customDimensions ?? undefined,
            inputToOutputDimension: this._dimensionMappings ?? undefined,
            biomeMappings: this._biomeMappings ?? undefined,
            mappings: this._blockMappings ?? undefined,
            nbtSettings: this._worldSettings ?? undefined,
            pruningList: this._pruningSettings ?? undefined,
            copyNbt: copyNbt,
            skipMaps: data.hasOwnProperty("mapConversion") && !data["mapConversion"],
            skipLootTables: data.hasOwnProperty("lootTableConversion") && !data["lootTableConversion"],
            skipItemConversion: data.hasOwnProperty("itemConversion") && !data["itemConversion"],
            customIdentifiers: !data.hasOwnProperty("customIdentifiers") || data["customIdentifiers"],
            skipBlockConnections: data.hasOwnProperty("blockConnections") && !data["blockConnections"],
            enableCompact: !data.hasOwnProperty("enableCompact") || data["enableCompact"],
            discardEmptyChunks: data.hasOwnProperty("discardEmptyChunks") && data["discardEmptyChunks"],
            preventYBiomeBlending: data.hasOwnProperty("preventYBiomeBlending") && data["preventYBiomeBlending"]
        }

        const cancelled = () => ({requestId, type: "error", cancelled: true, error: "The process was cancelled"});
        const finish = async (response, signal) => {
            if (response.type !== "response") return response; // Forward errors

            // Tell the user that we're zipping the output
            this.sendMessage({
                requestId: requestId,
                type: "progress_state",
                percentage: 0.999,
                animated: true,
                name: "Zipping output",
                continue: true
            });

            // Stream the output files into a ZIP so large worlds do not have to fit in RAM.
            try {
                // Use the user provided file name
                let outputFileName = (this._finalName ?? "output").replaceAll(/[^A-Za-z0-9_\-@]/g, "_");

                // Ensure that there are not too many underscores from replacement
                outputFileName = outputFileName.replace(/_{2,}/g, '_');

                // If the filename is empty or over 128 characters use "output"
                if (outputFileName.length === 0 || outputFileName.length >= 128) {
                    outputFileName = "output";
                }
                outputFileName = outputFileName + (outputType.startsWith("BEDROCK") ? ".mcworld" : ".zip");

                // Create the zip
                let outputZipPath = path.join(this._sessionPath, outputFileName);
                if (signal) {
                    await zipRecursive(worldOutputPath, outputZipPath, signal);
                    signal.throwIfAborted();
                } else {
                    await this.runNativeOperation(signal => zipRecursive(worldOutputPath, outputZipPath, signal));
                }

                // Add the file name
                response.output.download = "session://" + this._sessionID + "/" + outputFileName;

                // Return the response
                return response;
            } catch (e) {
                if (signal?.aborted) return cancelled();
                return {
                    requestId: response.requestId,
                    type: "error",
                    error: "Failed to create output ZIP.",
                    stackTrace: e.stack.toString() + "\n"
                };
            }
        };

        if (canConvertNative(request)) {
            const conversion = {controller: new AbortController()};
            this._nativeConversion = conversion;
            conversion.done = this.runNativeOperation(async sessionSignal => {
                const signal = AbortSignal.any([sessionSignal, conversion.controller.signal]);
                try {
                    await fs.rm(worldOutputPath, {recursive: true, force: true});
                    signal.throwIfAborted();
                    this.sendMessage({
                        requestId, type: "progress_state", percentage: 0,
                        animated: true, name: "Converting world", continue: true
                    });
                    let output;
                    try {
                        output = await convertNative(request, signal, () => {
                            this.sendMessage({
                                requestId, type: "progress_state", percentage: 0.999,
                                animated: true, name: "Compacting output", continue: true
                            });
                        });
                    } catch (error) {
                        if (signal.aborted) throw error;
                        log.info("The compatibility engine will convert this world", error.message);
                        return false;
                    }
                    signal.throwIfAborted();
                    if (!output) return false;
                    this.sendMessage(await finish({type: "response", requestId, output}, signal));
                    return true;
                } catch (error) {
                    if (!signal.aborted) throw error;
                    this.sendMessage(cancelled());
                    return true;
                } finally {
                    if (signal.aborted) await fs.rm(worldOutputPath, {recursive: true, force: true});
                }
            });
            try {
                if (await conversion.done) return;
            } finally {
                this._nativeConversion = null;
            }
        }

        if (!this._connected) return;
        // Ensure the world directory doesn't exist
        await fs.rm(worldOutputPath, {recursive: true, force: true});

        // Make the directory for output
        await fs.mkdir(worldOutputPath);

        if (copyNbt) {
            // Copy all the files but exclude level.dat, region, entities, data/map_.dat/idcounts.dat
            await fs.copy(worldInputPath, worldOutputPath, {
                filter: (src) => {
                    let relativePath = path.relative(worldInputPath, src);
                    let parts = relativePath.split(path.sep);

                    // Don't include any block data / entities (these are passed through Chunker)
                    if (parts.includes("region") || parts.includes("entities")) {
                        return false;
                    }

                    // Don't include in-game map data
                    if (parts.includes("data") && parts.length === 2 || parts.includes("maps") && parts.length === 4) {
                        let fileName = parts[parts.length - 1];
                        if (fileName === "idcounts.dat" || fileName === "last_id.dat" || fileName.startsWith("map_") && fileName.endsWith(".dat") || /^\d+\.dat$/.test(fileName)) {
                            return false;
                        }
                    }

                    // Don't include level.dat / session.lock
                    if (parts.length === 1 && (parts[0] === "level.dat" || parts[0] === "session.lock")) {
                        return false;
                    }

                    // Otherwise include the file
                    return true;
                }
            });
        }

        this.sendToProcess(request, finish);
    }
}