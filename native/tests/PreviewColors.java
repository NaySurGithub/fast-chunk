import com.google.gson.JsonParser;
import com.hivemc.chunker.conversion.WorldConverter;
import com.hivemc.chunker.conversion.encoding.java.JavaDataVersion;
import com.hivemc.chunker.conversion.encoding.java.JavaEncoders;
import com.hivemc.chunker.mapping.identifier.Identifier;
import com.hivemc.chunker.util.LegacyIdentifier;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Map;
import java.util.TreeMap;
import java.util.UUID;

/** Lists the preview color of every Java block: "name color", or "id metadata color" before Java 1.13. */
public class PreviewColors {
    public static void main(String[] args) throws Exception {
        for (int argument = 0; argument < args.length; argument += 2) {
            int dataVersion = Integer.parseInt(args[argument]);
            var converter = new WorldConverter(UUID.randomUUID()) {
                @Override
                public void logMissingMapping(MissingMappingType type, String identifier) {
                    // Every combination is tried, including those which never existed.
                }
            };
            var version = JavaDataVersion.getNearestVersion(dataVersion);
            var resolvers = JavaEncoders.getNearestEncoder(version).readerConstructor()
                    .construct(Path.of(".").toFile(), version.getVersion(), converter).buildResolvers(converter).build();
            if (dataVersion < 1519) {
                for (int id = 0; id < 4096; id++) {
                    for (byte data = 0; data < 16; data++) {
                        int color = resolvers.readBlock(new LegacyIdentifier(id, data)).getRGBColor();
                        if (color != 0) System.out.println(id + " " + data + " " + Integer.toHexString(color));
                    }
                }
                continue;
            }
            var blocks = JsonParser.parseString(Files.readString(Path.of(args[argument + 1]))).getAsJsonObject();
            for (var block : blocks.entrySet()) {
                int color = resolvers.readBlockIdentifier(new Identifier(block.getKey())).getRGBColor();
                for (var state : block.getValue().getAsJsonObject().getAsJsonArray("states")) {
                    var properties = state.getAsJsonObject().getAsJsonObject("properties");
                    if (properties == null) continue;
                    Map<String, Object> values = new TreeMap<>();
                    properties.entrySet().forEach(entry -> values.put(entry.getKey(), entry.getValue().getAsString()));
                    if (resolvers.readBlockIdentifier(Identifier.fromBoxed(block.getKey(), values)).getRGBColor() != color) {
                        throw new IllegalStateException("The color of " + block.getKey() + " depends on its state");
                    }
                }
                System.out.println(block.getKey() + " " + Integer.toHexString(color));
            }
        }
    }
}
