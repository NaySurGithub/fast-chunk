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

val buildInterface = tasks.register<NpmTask>("buildInterface") {
    group = "build"
    description = "Build the user interface"
    args.set(listOf("run", "build"))
    dependsOn("installDependencies")
}

val cliJar = providers.provider {
    project(":cli").tasks.named<AbstractArchiveTask>("shadowJar").get().archiveFile.get()
}
val configureNative = tasks.register<Exec>("configureNative") {
    group = "hidden"
    workingDir(rootProject.projectDir)
    commandLine("cmake", "-S", "native", "-B", "native/build", "-DCMAKE_BUILD_TYPE=Release")
}
val compileNative = tasks.register<Exec>("compileNative") {
    group = "hidden"
    workingDir(rootProject.projectDir)
    commandLine("cmake", "--build", "native/build", "--config", "Release", "--parallel")
    dependsOn(configureNative)
}
val buildNative = tasks.register<Exec>("buildNative") {
    group = "build"
    description = "Build the native converter and the graphical application"
    workingDir(rootProject.projectDir)
    commandLine("cmake", "--install", "native/build", "--config", "Release", "--prefix", "native/build/package")
    dependsOn(compileNative)
}
val conversionTables = rootProject.layout.projectDirectory.file("native/build/package/conversion-tables.bin")
val buildConversionTables = tasks.register<Exec>("buildConversionTables") {
    group = "build"
    description = "Generate the native Java-to-Bedrock conversion tables for the desktop app"
    dependsOn(":cli:shadowJar", buildNative)
    workingDir(rootProject.projectDir)
    inputs.file(cliJar)
    inputs.files(fileTree("../native/tests") { include("*.java", "*.py") })
    inputs.dir("../cli/data/java")
    outputs.file(conversionTables)
    doFirst {
        val windows = Os.isFamily(Os.FAMILY_WINDOWS)
        val javaHome = System.getenv("JAVA_HOME")
        val java = if (javaHome.isNullOrEmpty()) "java" else {
            file(javaHome).resolve("bin").resolve(if (windows) "java.exe" else "java").absolutePath
        }
        commandLine(
            if (windows) "python" else "python3",
            "native/tests/world_parity.py", "native/build/package/fast-chunk-native", cliJar.get().asFile.absolutePath,
            "--java", java, "--package-profiles", conversionTables.asFile.absolutePath
        )
    }
}

tasks.register<Exec>("build") {
    group = "build"
    description = "Build and test the graphical application, found in build/desktop-artifacts"
    dependsOn(buildInterface, buildConversionTables, ":cli:nativeEngine")
    workingDir(rootProject.projectDir)
    commandLine(if (Os.isFamily(Os.FAMILY_WINDOWS)) "python" else "python3", "native/tests/package_desktop.py")
}
