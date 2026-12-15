import com.github.gradle.node.npm.task.NpmTask
import org.apache.tools.ant.taskdefs.condition.Os

plugins {
    alias(libs.plugins.node)
}

dependencies {
    project(":cli")
}

node {
    version.set("26.13.1")
    npmVersion.set("12.2.3")
    download.set(true)
}

// Hide tasks which aren't used (from node gradle plugin)
tasks.configureEach {
    if (name.startsWith("yarn") || name.startsWith("pnpm") || name.startsWith("npm")) {
        group = "hidden"
    }
}

tasks.register<NpmTask>("installDependencies") {
    group = "build"
    description = "Install npm dependencies"
    args.set(listOf("install"))
}

tasks.register<NpmTask>("test") {
    group = "verification"
    description = "Run electron unit tests"
    args.set(listOf("test"))

    // Ensure dependencies are installed before running the tests
    dependsOn("installDependencies")
}

val cliJar = providers.provider {
    project(":cli").tasks.named<AbstractArchiveTask>("shadowJar").get().archiveFile.get()
}
val nativeProfiles = rootProject.layout.projectDirectory.dir("native/build/package/profiles")
val buildNativeProfiles = tasks.register<Exec>("buildNativeProfiles") {
    group = "build"
    description = "Generate the native Java-to-Bedrock profiles for the desktop app"
    dependsOn(":cli:shadowJar")
    workingDir(rootProject.projectDir)
    inputs.file(cliJar)
    inputs.files(fileTree("../native/tests") { include("*.java", "*.py") })
    inputs.dir("../cli/data/java")
    outputs.dir(nativeProfiles)
    doFirst {
        val windows = Os.isFamily(Os.FAMILY_WINDOWS)
        val javaHome = System.getenv("JAVA_HOME")
        val java = if (javaHome.isNullOrEmpty()) "java" else {
            file(javaHome).resolve("bin").resolve(if (windows) "java.exe" else "java").absolutePath
        }
        commandLine(
            if (windows) "python" else "python3",
            "native/tests/world_parity.py", "native/build/package/fast-chunk-native", cliJar.get().asFile.absolutePath,
            "--java", java, "--package-profiles", nativeProfiles.asFile.absolutePath
        )
    }
}

tasks.register<NpmTask>("build") {
    group = "build"
    description = "Run npm build"
    args.set(listOf("run", "build"))

    // Clean dist folder
    doFirst {
        delete(layout.projectDirectory.dir("electron").dir("dist"))
    }

    // Ensure dependencies are installed, the tests pass and we have a packagedChunker
    val jpackage = project(":cli").tasks.named("jpackage");
    dependsOn("installDependencies", "test", jpackage, buildNativeProfiles)

    // Copy results
    var buildType = "unknown";
    if (Os.isFamily(Os.FAMILY_WINDOWS)) {
        buildType = "windows"
    } else if (Os.isFamily(Os.FAMILY_MAC)) {
        buildType = "mac"
    } else if (Os.isFamily(Os.FAMILY_UNIX)) {
        buildType = "linux"
    }
    doLast {
        copy {
            from(layout.projectDirectory.dir("electron").dir("dist"))
            into(rootProject.projectDir.resolve("build").resolve("libs").resolve(buildType))
            include("chunker*", "Chunker*", "Fast-chunk*", "fast-chunk*", "*-unpacked/**")
        }
    }
}

tasks.register<NpmTask>("start") {
    group = "build"
    description =
        "Run npm start (Note: Through gradle this will not stop properly, you will need to kill the node process)"
    args.set(listOf("run", "start"))

    // Ensure dependencies are installed and we have a chunker build
    val cliBuild = project(":cli").tasks.named("build");
    dependsOn("installDependencies", cliBuild, buildNativeProfiles)
}