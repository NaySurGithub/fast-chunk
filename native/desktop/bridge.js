// Gives the interface the functions which it expects from its application.
(() => {
    const host = window.chrome?.webview ?? window.webkit.messageHandlers.fastChunk;
    const sessions = new Map();
    const paths = new Map();
    let nextPath = 0;
    const send = message => host.postMessage(JSON.stringify(message));

    window.fastChunkReceive = message => {
        if (message.type === "path") {
            paths.get(message.id)?.(message.path);
            paths.delete(message.id);
            return;
        }
        const handlers = sessions.get(message.session);
        if (!handlers) return;
        const event = message.event;
        if (event.type === "open") {
            handlers.onopen();
        } else if (event.type === "message") {
            handlers.onmessage({data: event.data});
        } else if (event.type === "close") {
            sessions.delete(message.session);
            handlers.onclose({code: event.code});
        }
    };

    window.chunker = {
        ...FAST_CHUNK_VERSION_INFO,
        // Browsers hide the location of a file, only the application knows it.
        getPathForFile: (file, path) => new Promise(resolve => {
            const id = nextPath++;
            paths.set(id, resolve);
            const message = JSON.stringify({type: "path", id, path});
            if (host.postMessageWithAdditionalObjects) host.postMessageWithAdditionalObjects(message, [file]);
            else host.postMessage(message);
        }),
        connect: handlers => {
            const session = crypto.randomUUID();
            sessions.set(session, handlers);
            const event = event => send({type: "event", session, event});
            send({type: "connect", session});
            return {
                send: data => event({type: "message", data}),
                close: (code, reason) => event({type: "close", code, reason})
            };
        }
    };
    if (!window.chrome?.webview) {
        // Chromium only shows the arrows of number fields which are in use.
        document.addEventListener("DOMContentLoaded", () => {
            const style = document.createElement("style");
            style.textContent = "input[type=number]:not(:hover, :focus)::-webkit-inner-spin-button { opacity: 0; }";
            document.head.append(style);
        });
    }
    if (FAST_CHUNK_PICKS_FOLDERS) {
        // This web engine cannot pick folders, so the application does it and lists the files of the world.
        const click = HTMLInputElement.prototype.click;
        HTMLInputElement.prototype.click = function () {
            if (!this.directory) return click.call(this);
            const id = nextPath++;
            paths.set(id, folder => {
                if (!folder) return;
                const files = folder.files.map(name => ({name, webkitRelativePath: folder.name + "/" + name}));
                Object.defineProperty(this, "files", {value: files, configurable: true});
                this.onchange(new Event("change"));
            });
            send({type: "folder", id});
        };
    }
    window.addEventListener("keydown", event => {
        if (event.key === "F12") send({type: "tools"});
    });
})();
