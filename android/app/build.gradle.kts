// SPDX-License-Identifier: GPL-3.0-or-later
import org.gradle.api.file.DirectoryProperty
import org.gradle.api.file.RegularFileProperty
import org.gradle.api.provider.Property
import org.gradle.api.tasks.Input
import org.gradle.api.tasks.InputDirectory
import org.gradle.api.tasks.InputFile
import org.gradle.api.tasks.Internal
import org.gradle.api.tasks.OutputDirectory
import org.gradle.api.tasks.PathSensitive
import org.gradle.api.tasks.PathSensitivity
import org.gradle.api.tasks.TaskAction
import org.gradle.process.ExecOperations
import javax.inject.Inject

plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
}

abstract class BuildNativeA32Runner @Inject constructor(
    private val execOperations: ExecOperations,
) : DefaultTask() {
    @get:InputDirectory
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val sources: DirectoryProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val protocol: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val kernelEntry: RegularFileProperty

    @get:InputFile
    @get:PathSensitive(PathSensitivity.RELATIVE)
    abstract val conditionHeader: RegularFileProperty

    @get:Internal
    abstract val ndkDirectory: DirectoryProperty

    @get:Input
    abstract val ndkVersion: Property<String>

    @get:Input
    abstract val minSdk: Property<Int>

    @get:OutputDirectory
    abstract val jniLibsDirectory: DirectoryProperty

    @TaskAction
    fun build() {
        val toolchains = ndkDirectory.dir("toolchains/llvm/prebuilt").get().asFile
        val clang = toolchains.listFiles().orEmpty().flatMap { host ->
            listOf(host.resolve("bin/clang"), host.resolve("bin/clang.exe"))
        }.singleOrNull { it.isFile } ?: error("No unambiguous NDK Clang installation in $toolchains")

        // Package Manager extracts executables for the app's selected ABI.
        // This file enters the ARM64 directory as a separate ARMv7 process.
        val output = jniLibsDirectory.file("arm64-v8a/libilemu_native_a32_runner.so").get().asFile
        output.parentFile.mkdirs()
        val source = sources.get().asFile
        execOperations.exec {
            commandLine(
                clang, "--target=armv7a-linux-androideabi${minSdk.get()}",
                "-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-fPIE", "-pie",
                "-Wl,-z,max-page-size=16384", "-Wl,--build-id",
                "-I" + conditionHeader.get().asFile.parentFile.parent,
                source.resolve("runner.c"), source.resolve("syscall.S"), "-o", output,
            )
        }
    }
}

// Keep package and native versions tied to the CMake project declaration.
val emulatorVersion = requireNotNull(
    Regex("""(?m)^project\(iLEmu\s+VERSION\s+(\d+)\.(\d+)\.(\d+)\s""")
        .find(providers.fileContents(layout.projectDirectory.file("../../CMakeLists.txt")).asText.get())
) { "CMake must declare an iLEmu major.minor.patch version" }
    .groupValues.drop(1).map(String::toInt)
require(emulatorVersion[1] in 0..999 && emulatorVersion[2] in 0..999)
val emulatorVersionCode = emulatorVersion[0].toLong() * 1_000_000 +
    emulatorVersion[1] * 1_000 + emulatorVersion[2]
require(emulatorVersionCode in 1..2_100_000_000)

val androidMinSdk = 28
val androidNdkVersion = "30.0.16248370"

android {
    namespace = "com.xxiao.ilemu"
    compileSdk { version = release(37) }
    ndkVersion = androidNdkVersion

    defaultConfig {
        applicationId = "com.xxiao.ilemu"
        minSdk = androidMinSdk
        targetSdk = 37
        versionCode = emulatorVersionCode.toInt()
        versionName = emulatorVersion.joinToString(".")
        ndk { abiFilters += "arm64-v8a" }
        externalNativeBuild {
            cmake {
                // Native libraries exchange C++ objects and exception state.
                arguments += listOf("-DCMAKE_BUILD_TYPE=RelWithDebInfo", "-DANDROID_STL=c++_shared", "-DILEMU_ENABLE_IPO=ON")
                targets += listOf("ilemu", "SDL2", "firmware_dmg", "firmware_decrypt", "firmware_hfstar")
            }
        }
    }
    buildTypes {
        release {
            optimization {
                enable = true
                packageScope = setOf("androidx.**", "kotlin.**", "kotlinx.**")
                keepRules {
                    files.add(file("proguard-rules.pro"))
                }
            }
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_11
        targetCompatibility = JavaVersion.VERSION_11
    }
    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.31.6"
        }
    }
    // The runner and firmware tools need executable paths in nativeLibraryDir.
    packaging { jniLibs.useLegacyPackaging = true }
    buildFeatures {
        compose = true
        viewBinding = true
        buildConfig = true
    }
}

val runnerSources = layout.projectDirectory.dir("../../src/execution/native_a32")
val buildNativeA32Runner = tasks.register<BuildNativeA32Runner>("buildNativeA32Runner") {
    sources.set(runnerSources.dir("runner"))
    protocol.set(runnerSources.file("protocol.h"))
    kernelEntry.set(layout.projectDirectory.file("../../src/execution/include/execution/kernel_entry.h"))
    conditionHeader.set(layout.projectDirectory.file("../../src/execution/arm/include/arm/condition.h"))
    ndkDirectory.set(androidComponents.sdkComponents.ndkDirectory)
    ndkVersion.set(androidNdkVersion)
    minSdk.set(androidMinSdk)
    jniLibsDirectory.set(layout.buildDirectory.dir("generated/native-a32/jniLibs"))
}
androidComponents.onVariants { variant ->
    variant.sources.jniLibs?.addGeneratedSourceDirectory(buildNativeA32Runner, BuildNativeA32Runner::jniLibsDirectory)
}

dependencies {
    implementation(project(":sdl"))
    implementation(libs.androidx.appcompat)
    implementation(libs.androidx.core.ktx)
    implementation(libs.material)
    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.activity.compose)
    implementation(libs.androidx.compose.ui)
    implementation(libs.androidx.compose.foundation)
    implementation(libs.androidx.compose.material3)
    implementation("androidx.documentfile:documentfile:1.0.1")
    implementation("com.liulishuo.okdownload:okdownload:1.0.7")
    implementation("com.liulishuo.okdownload:sqlite:1.0.7")
}
