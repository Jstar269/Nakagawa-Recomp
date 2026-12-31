// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

// The Nakagawa Android app: the launcher (the player, libmain.so) and the runtime libraries of the
// titles bundled with it (libnk_title_<id>.so). docs/ANDROID_DEVELOPMENT.md has the commands.
//
// Properties (-P on the command line or ~/.gradle/gradle.properties; nothing machine-specific is
// kept in the repository):
//   nk.demos    a showcase demos folder (tests/fixtures/showcase/showcase.py build --target
//               android writes it: packages/<disc>/, images/<disc>.iso, THIRD_PARTY_NOTICES/),
//               bundled as demos/: each package's completion-manifest.json and the files it
//               lists, the disc images and the notices. The app unpacks it into its files folder,
//               where the launcher's showcase discovery finds and validates it as it does on the
//               desktop, and Play starts each package's own lib<game>.so. arm64-v8a only. The
//               packages hold the build machine's paths: such an APK is a local build, never shared.
//   nk.titles   <title-id>=<package-dir>[;...]  packages built on a PC whose generated C is
//               compiled into libnk_title_<title-id>.so; each package's package.json and runtime
//               image are bundled as titles/<title-id>/{package.json,<title-id>_image.bin}, for
//               the debug route that starts TitleActivity from adb. <title-id> is the id the
//               package records (package.json title.id, the catalogue's, e.g. showcase-scene-v1).
//   Without either the app has the launcher only.
//   nk.abis     comma-separated ABIs, default arm64-v8a,x86_64.
//   nk.depsDir  where the pinned SDL3 and SDL3_ttf sources live, default <repo>/build/android-deps.
//   nk.depsFetch false: the sources in nk.depsDir are declared by the builder (a distribution's
//               build): never fetched, deleted or written, only checked offline against the pinned
//               commits (deps.cmake). Default true: fetched once, then reused.
//   nk.toolchain the --out folder of tools/android_toolchain.py: the on-device clang, lld, make and
//               Python, their sysroot, standard library and notices (android/toolchain/PROVENANCE.md),
//               bundled for arm64-v8a. Without it the app carries no toolchain.
//   nk.signing.storeFile, nk.signing.keyAlias  the release keystore (an absolute path outside the
//               repository) and its key's alias; with the passwords in the environment they sign the
//               release APK (releaseSigning, below). Without them assembleRelease writes it unsigned.

import java.io.File
import java.time.LocalDate
import java.time.format.DateTimeFormatter

plugins {
    id("com.android.application")
}

val repoRoot: File = rootDir.parentFile
val depsDir: String = File((findProperty("nk.depsDir") as String?) ?: File(repoRoot, "build/android-deps").path)
    .invariantSeparatorsPath
val depsFetch: Boolean = when (val value = (findProperty("nk.depsFetch") as String?) ?: "true") {
    "true" -> true
    "false" -> false
    else -> throw IllegalArgumentException("nk.depsFetch is '$value', not true or false")
}
val depsFetchFlag: String = "-DNK_ANDROID_DEPS_FETCH=${if (depsFetch) "ON" else "OFF"}"
val abis: List<String> = ((findProperty("nk.abis") as String?) ?: "arm64-v8a,x86_64")
    .split(",").map { it.trim() }.filter { it.isNotEmpty() }
/** A package's package.json, or a refusal naming the property, the package and the reason. */
fun readPackage(property: String, dir: File): Map<*, *> {
    val file = File(dir, "package.json")
    require(file.isFile) { "$property: $dir holds no package.json; build the package there" }
    val parsed = try {
        groovy.json.JsonSlurper().parse(file)
    } catch (e: Exception) {
        throw IllegalArgumentException("$property: $file is not readable JSON: ${e.message}")
    }
    require(parsed is Map<*, *>) { "$property: $file is not a package description" }
    return parsed
}

/** The executable a package records (package.json executable.path). */
fun packageExecutable(property: String, dir: File, pkg: Map<*, *>): String =
    ((pkg["executable"] as? Map<*, *>)?.get("path") as? String)?.takeIf { it.isNotEmpty() }
        ?: throw IllegalArgumentException("$property: $dir/package.json records no executable.path")

/**
 * A title bundled by nk.titles: its catalogue id (the name of everything the APK holds for it),
 * the package folder, the package's runtime image, and the name its generated C files carry.
 */
data class BundledTitle(val id: String, val dir: File, val image: File, val codeName: String)

val titles: List<BundledTitle> = ((findProperty("nk.titles") as String?) ?: "")
    .split(";").map { it.trim() }.filter { it.isNotEmpty() }.map { entry ->
        val at = entry.indexOf('=')
        require(at > 0) { "nk.titles entry '$entry' is not <title-id>=<package-dir>" }
        val id = entry.substring(0, at)
        require(Regex("[A-Za-z0-9._-]+").matches(id)) { "nk.titles '$id' is not a title id" }
        val dir = File(entry.substring(at + 1))
        val pkg = readPackage("nk.titles '$id'", dir)
        val recorded = (pkg["title"] as? Map<*, *>)?.get("id") as? String
        require(recorded == id) {
            "nk.titles '$id': $dir holds the package of '$recorded'; name it by the title id its package.json records"
        }
        // Every package reader takes the runtime image beside the executable as
        // <executable stem>_image.bin: showcase-scene_image.bin for a host package's
        // showcase-scene(.exe), libshowcase-scene_image.bin for an Android package's
        // libshowcase-scene.so. The generated C is named for the game: showcase-scene_recomp*.c.
        val executable = File(packageExecutable("nk.titles '$id'", dir, pkg)).name
        val stem = executable.substringBeforeLast('.').takeIf { executable.contains('.') && it.isNotEmpty() }
            ?: executable
        val codeName = if (executable.endsWith(".so") && stem.startsWith("lib")) stem.removePrefix("lib") else stem
        val image = File(dir, "${stem}_image.bin")
        // stageBundledAssets copies the image; a Sync skips a missing source without an error,
        // so an APK would ship the title's library with no image to run it.
        require(image.isFile) { "nk.titles '$id': $dir holds no ${image.name}; build the title's package there" }
        BundledTitle(id, dir, image, codeName)
    }

/** The ELF machine of a library: 183 is AArch64, the only ABI an nk.demos package may target. */
fun elfMachine(file: File): Int? {
    if (!file.isFile) return null
    val header = ByteArray(20)
    file.inputStream().use { if (it.readNBytes(header, 0, header.size) != header.size) return null }
    if (header[0] != 0x7f.toByte() || header[1] != 'E'.code.toByte() ||
        header[2] != 'L'.code.toByte() || header[3] != 'F'.code.toByte()) return null
    return (header[18].toInt() and 0xff) or ((header[19].toInt() and 0xff) shl 8)
}

/** An nk.demos package: its folder (packages/<disc>) and the files its completion manifest lists. */
data class DemoPackage(val dir: File, val listed: List<String>)

/** The files a package's completion-manifest.json lists, each a plain relative path to a file. */
fun completionArtifacts(property: String, dir: File): List<String> {
    val file = File(dir, "completion-manifest.json")
    require(file.isFile) { "$property: $dir holds no completion-manifest.json; build the package there" }
    val parsed = try {
        groovy.json.JsonSlurper().parse(file)
    } catch (e: Exception) {
        throw IllegalArgumentException("$property: $file is not readable JSON: ${e.message}")
    }
    val artifacts = ((parsed as? Map<*, *>)?.get("artifacts") as? List<*>).orEmpty()
        .map { (it as? Map<*, *>)?.get("path") as? String }
    require(artifacts.isNotEmpty() && artifacts.all { it != null }) { "$property: $file lists no artifacts" }
    return artifacts.filterNotNull().onEach { path ->
        // Copied by name below: no pattern characters, no way out of the package folder.
        require(Regex("[A-Za-z0-9._+-]+(/[A-Za-z0-9._+-]+)*").matches(path) &&
            path.split('/').none { it == "." || it == ".." }) { "$property: $file lists '$path'" }
        require(File(dir, path).isFile) { "$property: $path, listed in $file, is missing; build the package again" }
    }
}

val demoPackages: List<DemoPackage> = (findProperty("nk.demos") as String?)?.let { File(it) }?.let { root ->
    require(abis == listOf("arm64-v8a")) {
        "nk.demos packages are built for arm64-v8a only; set -Pnk.abis=arm64-v8a"
    }
    val packages = File(root, "packages").listFiles()?.filter { it.isDirectory }.orEmpty()
    require(packages.isNotEmpty()) {
        "nk.demos '$root' holds no packages/<disc>; run showcase.py build --target android with that folder as NK_SHOWCASE_DEMO_ROOT"
    }
    packages.map { dir ->
        val property = "nk.demos package ${dir.name}"
        val executable = packageExecutable(property, dir, readPackage(property, dir))
        require(executable.startsWith("lib") && executable.endsWith(".so") && !executable.contains('/')) {
            "$property is built for a desktop ($executable), not Android; build it with showcase.py build --target android"
        }
        require(elfMachine(File(dir, executable)) == 183) {
            "$property: $executable is missing or not an arm64-v8a library"
        }
        require(File(root, "images/${dir.name}.iso").isFile) {
            "nk.demos '$root' holds no images/${dir.name}.iso for package ${dir.name}"
        }
        DemoPackage(dir, completionArtifacts(property, dir))
    }
}.orEmpty()
val demos: File? = (findProperty("nk.demos") as String?)?.let { File(it) }
val nativeTargets: List<String> =
    listOf("nakagawa_player", "SDL3-shared", "SDL3_ttf-shared") + titles.map { "nk_title_${it.id}" }
// NK_ANDROID_TITLES for CMakeLists.txt: one <title-id>=<code-name>=<package-dir> entry per title,
// as a CMake list; empty without nk.titles. Joined here, outside the cmake { } block, so the call
// has no DSL receiver around it.
val nativeTitleEntries: String = titles.joinToString(";") {
    "${it.id}=${it.codeName}=${it.dir.invariantSeparatorsPath}"
}
// The app's version is the player's: NK_PLAYER_VERSION in src/player/ui/player_ui_nk.h, the
// number the About page shows and the Windows executables carry (tools/make_app_icon.py reads it
// there too). Android shows versionName in Settings > Apps; it compares versionCode, and refuses
// an update whose code is lower than the installed one's, so the code follows the version's
// order: (MAJOR*100 + MINOR)*100 + PATCH, times 1000, plus 0 for X.Y.Z-dev, N for X.Y.Z-rc.N
// and 999 for the release X.Y.Z. So 0.0.4 is 4999, 0.1.0-dev is 100000, 0.1.0-rc.1 is 100001,
// and 0.1.0 is 100999. Any other form of version stops the build here, with the version it read.
// The header must define it once, as one string literal with at most a comment after it: C joins
// adjacent literals, so `"0.1.0" "-dev"` is the player's 0.1.0-dev, and a reader that took the
// first literal would give that dev build the release's versionCode. Any other form stops too.
val playerVersionHeader = File(repoRoot, "src/player/ui/player_ui_nk.h")

/** The version NK_PLAYER_VERSION's one definition in [header] spells, or a refusal saying why. */
fun playerVersionFrom(header: String, source: String): String {
    val definitions = Regex("""(?m)^[ \t]*#[ \t]*define[ \t]+NK_PLAYER_VERSION\b.*$""")
        .findAll(header.replace("\r\n", "\n")).map { it.value }.toList()
    require(definitions.size == 1) {
        "$source defines NK_PLAYER_VERSION ${definitions.size} times; the Android build reads exactly one definition"
    }
    return Regex("""#define[ \t]+NK_PLAYER_VERSION[ \t]+"([^"\\]+)"[ \t]*(?://.*|/\*(?:[^*]|\*(?!/))*\*/[ \t]*)?""")
        .matchEntire(definitions[0])?.groupValues?.get(1)
        ?: throw IllegalArgumentException(
            "$source: '${definitions[0]}' is not #define NK_PLAYER_VERSION \"<version>\" with at most a comment " +
                "after it; the Android build reads no other form")
}

val playerVersion: String = playerVersionFrom(playerVersionHeader.readText(), playerVersionHeader.path)

// Use the plan's UTC date, even if the build finishes after midnight (#6302).
val nightly = providers.gradleProperty("nk.nightly.versionName").orNull

fun nightlyVersionCode(name: String): Int {
    val date = Regex("""nightly-(20[0-9]{6})-[0-9a-f]{7}""").matchEntire(name)?.groupValues?.get(1)
        ?: throw IllegalArgumentException("Expected nightly-YYYYMMDD and a seven-digit commit ID")
    LocalDate.parse(date, DateTimeFormatter.BASIC_ISO_DATE)
    return date.toInt()
}

/** The versionCode of a player version (above), or a refusal naming the version. */
fun androidVersionCode(version: String): Int {
    val parts = Regex("""(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(?:-(dev|rc\.([1-9][0-9]*)))?""")
        .matchEntire(version)?.groupValues
        ?: throw IllegalArgumentException(
            "NK_PLAYER_VERSION '$version' is not X.Y.Z, X.Y.Z-dev or X.Y.Z-rc.N; android/app/build.gradle.kts " +
                "has no versionCode for it")
    val (major, minor, patch) = parts.subList(1, 4).map { it.toLong() }
    require(major <= 209 && minor <= 99 && patch <= 99) {
        "NK_PLAYER_VERSION '$version' is past the versionCode scheme's range (MAJOR 209, MINOR and PATCH 99)"
    }
    val stage = when {
        parts[4].isEmpty() -> 999L
        parts[4] == "dev" -> 0L
        else -> parts[5].toLong().also {
            require(it <= 998) { "NK_PLAYER_VERSION '$version': a release candidate number above 998" }
        }
    }
    return (((major * 100 + minor) * 100 + patch) * 1000 + stage).toInt()
}

// Checked on every build, so a change to either reader or to the scheme fails here, not on a
// device. The reader takes these headers, and the version each spells:
mapOf(
    "#define NK_PLAYER_VERSION \"0.1.0\"\n" to "0.1.0",
    "/* the player */\r\n#define NK_PLAYER_VERSION \"0.1.0-dev\" /* the next release */\r\n" to "0.1.0-dev",
    "#define NK_PLAYER_VERSION\t\"0.1.0-rc.2\"  // a candidate\n" to "0.1.0-rc.2",
).forEach { (header, version) ->
    check(playerVersionFrom(header, "a check") == version) { "the version reader does not read $version" }
}
// and refuses these: a second literal or a macro after the first, a continued line or comment, an
// escape, a second definition, and none.
listOf(
    "#define NK_PLAYER_VERSION \"0.1.0\" \"-dev\"\n",
    "#define NK_PLAYER_VERSION \"0.1.0\" NK_SUFFIX\n",
    "#define NK_PLAYER_VERSION \"0.1.0\" /* a */ \"-dev\"\n",
    "#define NK_PLAYER_VERSION \"0.1.0\" \\\n    \"-dev\"\n",
    "#define NK_PLAYER_VERSION \"0.1.0\" /* to be\n   continued */\n",
    "#define NK_PLAYER_VERSION \"0.1\\x2e0\"\n",
    "#define NK_PLAYER_VERSION \"0.1.0\"\n#define NK_PLAYER_VERSION \"0.2.0\"\n",
    "#define NK_PLAYER_VERSION_MAJOR 0\n",
).forEach { header ->
    check(runCatching { playerVersionFrom(header, "a check") }.isFailure) {
        "the version reader takes a header it must refuse: $header"
    }
}
// The scheme orders the project's versions as the update check does (tests/native/test_update_check.c),
// edges included: a two-digit and the last release candidate come before their release, and the
// last version the range allows comes last.
listOf("0.0.3", "0.0.4", "0.1.0-dev", "0.1.0-rc.1", "0.1.0-rc.2", "0.1.0-rc.10", "0.1.0-rc.998", "0.1.0",
    "0.1.1-dev", "0.2.0-dev", "1.0.0", "209.99.99")
    .map { androidVersionCode(it) }.zipWithNext().forEach { (older, newer) ->
        check(older < newer) { "the versionCode scheme does not increase from $older to $newer" }
    }
// The codes the comment above names, and the largest, under Google Play's 2,100,000,000.
mapOf("0.0.4" to 4999, "0.1.0-dev" to 100000, "0.1.0-rc.1" to 100001, "0.1.0-rc.998" to 100998,
    "0.1.0" to 100999, "209.99.99" to 2099999999).forEach { (version, code) ->
    check(androidVersionCode(version) == code) { "the versionCode of $version is not $code" }
}
// The versions the scheme refuses.
listOf("0.1", "v0.1.0", "0.1.0-beta.1", "0.1.0+build.7", "0.1.0-rc.0", "0.1.0-rc.999", "0.100.0", "210.0.0")
    .forEach { version ->
        check(runCatching { androidVersionCode(version) }.isFailure) {
            "the versionCode scheme takes $version, which it must refuse"
        }
    }

// Release signing (#4004). assembleRelease writes app-release-unsigned.apk: the default, the file the
// owner signs offline (docs/RELEASE_SIGNING.md, "Android APK") and the one two builds of a commit are
// compared by. Gradle signs the release APK only when the builder names all four settings below from
// outside the repository: the keystore, by its absolute path, and the key's alias as a Gradle property
// (-P, or ~/.gradle/gradle.properties) or an environment variable; the two passwords only as
// environment variables, so that neither is in a command line, a shell history or a properties file.
// Some of the four without the others, a password given as a property, a keystore inside the
// checkout or not a file, and nk.demos or nk.titles (local builds that carry the build machine's
// paths and are never shared) stop the build, naming the settings and never printing a value.
data class ReleaseSigning(val storeFile: File, val storePassword: String, val keyAlias: String, val keyPassword: String) {
    override fun toString(): String = "ReleaseSigning(storeFile=$storeFile, keyAlias=<set>, passwords=<set>)"
}

/** The release signing the settings name, null for an unsigned release APK, or a refusal saying why. */
fun releaseSigningFrom(
    propertyOf: (String) -> String?,
    environmentOf: (String) -> String?,
    checkout: File,
    localBundles: List<String>,
    isFile: (File) -> Boolean,
): ReleaseSigning? {
    for (name in listOf("nk.signing.storePassword", "nk.signing.keyPassword")) {
        require(propertyOf(name) == null) {
            "$name is set: the release signing passwords are read only from the environment " +
                "(NK_ANDROID_SIGNING_STORE_PASSWORD, NK_ANDROID_SIGNING_KEY_PASSWORD), never from a Gradle property"
        }
    }
    fun setting(propertyName: String?, variable: String): String? =
        (propertyName?.let(propertyOf) ?: environmentOf(variable))?.takeIf { it.isNotEmpty() }
    val named = linkedMapOf(
        "nk.signing.storeFile or NK_ANDROID_SIGNING_STORE_FILE" to setting("nk.signing.storeFile", "NK_ANDROID_SIGNING_STORE_FILE"),
        "nk.signing.keyAlias or NK_ANDROID_SIGNING_KEY_ALIAS" to setting("nk.signing.keyAlias", "NK_ANDROID_SIGNING_KEY_ALIAS"),
        "NK_ANDROID_SIGNING_STORE_PASSWORD" to setting(null, "NK_ANDROID_SIGNING_STORE_PASSWORD"),
        "NK_ANDROID_SIGNING_KEY_PASSWORD" to setting(null, "NK_ANDROID_SIGNING_KEY_PASSWORD"),
    )
    if (named.values.all { it == null }) return null
    val missing = named.filterValues { it == null }.keys
    require(missing.isEmpty()) {
        "release signing is half named: ${missing.joinToString(", ")} not set. Name all four to sign the " +
            "release APK, or none for the unsigned one"
    }
    require(localBundles.isEmpty()) {
        "release signing with ${localBundles.joinToString(" and ")}: an APK that bundles them is a local build " +
            "that carries the build machine's paths and is never signed for release"
    }
    val (store, alias, storePassword, keyPassword) = named.values.map { it!! }
    val storeFile = File(store)
    // Each refusal names the setting, never its value: not even the keystore's path is printed.
    val storeSetting = "nk.signing.storeFile or NK_ANDROID_SIGNING_STORE_FILE"
    require(storeFile.isAbsolute) { "$storeSetting is not an absolute path; name the release keystore by its absolute path" }
    require(!storeFile.canonicalFile.toPath().startsWith(checkout.canonicalFile.toPath())) {
        "$storeSetting names a keystore inside the checkout; keep the release keystore outside the repository"
    }
    require(isFile(storeFile)) { "$storeSetting does not name a file" }
    return ReleaseSigning(storeFile, storePassword, alias, keyPassword)
}

// Checked on every build, as the version scheme is. The settings each case gives, by name:
run {
    val outside = File(repoRoot.absoluteFile.parentFile, "nk-release-check.keystore").path
    val all = mapOf(
        "nk.signing.storeFile" to outside, "nk.signing.keyAlias" to "check-alias",
        "NK_ANDROID_SIGNING_STORE_PASSWORD" to "check-store-secret", "NK_ANDROID_SIGNING_KEY_PASSWORD" to "check-key-secret",
    )
    fun signing(settings: Map<String, String>, bundles: List<String> = emptyList(), isFile: Boolean = true) =
        runCatching {
            releaseSigningFrom({ settings[it] }, { settings[it] }, repoRoot, bundles) { isFile }
        }
    check(signing(emptyMap()).getOrThrow() == null) { "release signing is not off when nothing names it" }
    check(signing(all).getOrThrow() == ReleaseSigning(File(outside), "check-store-secret", "check-alias", "check-key-secret")) {
        "release signing does not take the four settings it is given"
    }
    val environmentOnly = all.mapKeys { (name, _) ->
        mapOf("nk.signing.storeFile" to "NK_ANDROID_SIGNING_STORE_FILE", "nk.signing.keyAlias" to "NK_ANDROID_SIGNING_KEY_ALIAS")[name] ?: name
    }
    check(signing(environmentOnly).getOrNull()?.keyAlias == "check-alias") { "release signing does not read the environment" }
    // Refused: each setting missing in turn, a password as a property, a keystore inside the checkout,
    // a relative path, a missing file, and a local bundle. No refusal repeats any value its case
    // gives (a path, the alias, a password), nor the checkout's path.
    val refusals = (all.keys.map { name -> all - name } + listOf(
        all + ("nk.signing.storePassword" to "check-store-secret"),
        all + ("nk.signing.keyPassword" to "check-key-secret"),
        mapOf("NK_ANDROID_SIGNING_STORE_PASSWORD" to "check-store-secret"),
        all + ("nk.signing.storeFile" to File(repoRoot, "android/nk-release-check.keystore").path),
        all + ("nk.signing.storeFile" to "nk-release-check.keystore"),
    )).map { it to signing(it) } + listOf(all to signing(all, isFile = false), all to signing(all, bundles = listOf("nk.demos")))
    refusals.forEachIndexed { index, (settings, result) ->
        val message = result.exceptionOrNull()?.message
        check(message != null) { "release signing takes settings it must refuse (case $index)" }
        check((settings.values + repoRoot.path).none { message.contains(it) }) {
            "a release signing refusal repeats a value it was given (case $index)"
        }
    }
}

val releaseSigning: ReleaseSigning? = releaseSigningFrom(
    { name -> findProperty(name) as String? },
    { name -> System.getenv(name) },
    repoRoot,
    listOfNotNull(
        "nk.demos".takeIf { findProperty("nk.demos") != null },
        "nk.titles".takeIf { !(findProperty("nk.titles") as String?).isNullOrBlank() },
    ),
) { it.isFile }
require(nightly == null || releaseSigning == null) { "A nightly build cannot use release signing" }

val bundledAssets: File = layout.buildDirectory.dir("generated/nk-assets").get().asFile
val toolchain: File? = (findProperty("nk.toolchain") as String?)?.let { File(it) }?.also { dir ->
    require(File(dir, "toolchain-manifest.json").isFile) {
        "nk.toolchain '$dir' holds no toolchain-manifest.json; run tools/android_toolchain.py --out there"
    }
    require(abis == listOf("arm64-v8a")) { "nk.toolchain is built for arm64-v8a only; set -Pnk.abis=arm64-v8a" }
}

// SDL's android-project Java classes are compiled from the pinned checkout, so it must exist
// before Java compiles; the native build reuses the same checkout.
val fetchNativeDeps = tasks.register<Exec>("fetchNativeDeps") {
    description = "Fetches the pinned SDL3 and SDL3_ttf sources, or checks the declared ones (nk.depsFetch=false)"
    commandLine("cmake", "-DNK_ANDROID_DEPS_DIR=$depsDir", depsFetchFlag, "-P", File(projectDir, "deps.cmake").path)
}

// The runtime's VFPU lookup tables. A Sync skips a missing source without an error, and a title
// without its tables stops at its first transcendental VFPU instruction, so check them here.
val vfpuTables = File(repoRoot, "assets/vfpu")
require(File(vfpuTables, "PROVENANCE.json").isFile) {
    "$vfpuTables holds no PROVENANCE.json; the app bundles the runtime's VFPU tables from there"
}

// The launcher's fonts, music and disc list, which a release package's source/ leaves to its bin/ (#5987).
val playerBin = File(repoRoot.parentFile, "bin")
val playerRoot = if (repoRoot.name == "source" && File(playerBin, "assets").isDirectory) playerBin else repoRoot
for (path in listOf("assets/music/launcher/ChillLofi.ogg", "assets/music/launcher/PROVENANCE.md",
                    "assets/redump/redump-psp.zip", "assets/fonts/ui/manifest.json")) {
    require(File(playerRoot, path).isFile) { "Missing $path in $playerRoot" }
}

// The project's replacement PSP fonts (#4012), which a game draws its text with when the user has
// not imported their PSP's own: the 18 PGFs `make project-fonts` generates from the pinned sources
// (mk/housekeeping.mk), each with its licence text (<name>-OFL.txt) and manifest (<name>.json), as
// the desktop player ships them. Make runs with the Python the build names (nk.python, else python
// on Windows and python3 elsewhere) and writes under the checkout's build/ tree (the Makefile
// refuses a BUILD_ROOT elsewhere in the checkout); nk.make names another make program. The app unpacks them to <files>/font, the folder a title launch names as
// SR_FONTDIR (src/core/nk_launch.c, nk_launch_project_font_root).
val projectFonts: List<String> = listOf(
    "nkjpn", "nkkr", "nkltn", "nkltns",
    "nkltn1", "nkltn2", "nkltn3", "nkltn4", "nkltn5", "nkltn6", "nkltn7",
    "nkltn9", "nkltn10", "nkltn11", "nkltn12", "nkltn13", "nkltn14", "nkltn15",
)
val projectFontBuildRoot: File = File(repoRoot, "build/android-project-fonts")
val projectFontDir = File(projectFontBuildRoot, "project-font")
val onWindows: Boolean = System.getProperty("os.name").startsWith("Windows")
val makeProgram: String = (findProperty("nk.make") as String?) ?: if (onWindows) "mingw32-make" else "make"
val pythonProgram: String = (findProperty("nk.python") as String?) ?: if (onWindows) "python" else "python3"
val generateProjectFonts = tasks.register<Exec>("generateProjectFonts") {
    description = "Generates the project's replacement PSP fonts (make project-fonts)"
    workingDir = repoRoot
    commandLine(
        makeProgram, "--no-print-directory", "project-fonts",
        "BUILD_ROOT=${projectFontBuildRoot.invariantSeparatorsPath}", "PYTHON=$pythonProgram",
    )
    // A Sync skips a missing source without an error, so an APK would ship without a font.
    doLast {
        for (name in projectFonts) {
            for (file in listOf("$name.pgf", "$name.json", "$name-OFL.txt")) {
                if (!File(projectFontDir, file).isFile) {
                    throw GradleException("make project-fonts wrote no $file in $projectFontDir")
                }
            }
        }
    }
}

// With nk.toolchain the device also builds a title's package: the project source that build needs
// (build-tree.tar, laid out as source/... plus .nakagawa-install.json) and the SDL3 and SDL3_ttf
// headers (sdl3-include.tar), written by tools/android_toolchain.py --build-tree from the tracked
// files of this checkout and the pinned SDL checkouts (each include root holds SDL3/ or SDL3_ttf/).
// They land at assets/toolchain/ beside the staged archives, under their own generated asset root,
// which only an nk.toolchain build adds. It has no up-to-date check (outputs.upToDateWhen { false }):
// the tracked files are the input, git names them, and a stale tree would put an old source on the
// device; the step takes seconds.
val toolchainBuildTreeAssets: File = layout.buildDirectory.dir("generated/nk-toolchain-assets").get().asFile
val stageBuildTree = toolchain?.let {
    tasks.register<Exec>("stageBuildTree") {
        description = "Writes build-tree.tar and sdl3-include.tar for the on-device package build (nk.toolchain)"
        dependsOn(fetchNativeDeps)
        val out = File(toolchainBuildTreeAssets, "toolchain")
        workingDir = repoRoot
        commandLine(
            pythonProgram, "-I", File(repoRoot, "tools/android_toolchain.py").path,
            "--build-tree", out.path, "--repo", repoRoot.path,
            "--sdl3-include", File(depsDir, "SDL/include").path,
            "--sdl3-ttf-include", File(depsDir, "SDL_ttf/include").path,
        )
        outputs.dir(toolchainBuildTreeAssets)
        outputs.upToDateWhen { false }
        // A file the last run wrote must not outlive its source in the APK.
        doFirst {
            toolchainBuildTreeAssets.deleteRecursively()
            out.mkdirs()
        }
        // An asset folder skips a missing file without an error, so the APK would lack the archive.
        doLast {
            for (name in listOf("build-tree.tar", "sdl3-include.tar")) {
                if (!File(out, name).isFile) throw GradleException("android_toolchain.py --build-tree wrote no $name in $out")
            }
        }
    }
}

// The licence texts of the components inside the project's own libraries (libchdr, Zstandard, miniz,
// rcheevos, FFmpeg's ATRAC decoder and the rest), as tools/package_notices.py writes them for the
// Windows packages, with the index and the source and relink pages. It fails when a text is missing.
val projectNotices: File = layout.buildDirectory.dir("generated/nk-notices").get().asFile
val generateProjectNotices = tasks.register<Exec>("generateProjectNotices") {
    description = "Generates the third-party notices (tools/package_notices.py)"
    workingDir = repoRoot
    commandLine(pythonProgram, "tools/package_notices.py", projectNotices.path)
    doFirst {
        projectNotices.deleteRecursively()
        projectNotices.mkdirs()
    }
}

// The files the app unpacks on first start (LauncherActivity): the UI fonts, the project's
// replacement PSP fonts, the launcher music's track (#2207), the bundled Redump PSP list the disc
// check reads, the runtime's VFPU lookup tables (assets/vfpu, with their PROVENANCE.json), and for
// each bundled title its flat image and package description.
val stageBundledAssets = tasks.register<Sync>("stageBundledAssets") {
    // The licence texts below are read from the pinned checkout the native build compiles.
    dependsOn(fetchNativeDeps)
    dependsOn(generateProjectFonts)
    dependsOn(generateProjectNotices)
    into(bundledAssets)
    from(File(playerRoot, "assets/fonts/ui")) { into("app/assets/fonts/ui") }
    from(projectFontDir) {
        include(projectFonts.flatMap { listOf("$it.pgf", "$it.json", "$it-OFL.txt") })
        into("app/font")
    }
    // libSDL3_ttf.so carries SDL_ttf (zlib), FreeType (FTL), HarfBuzz (MIT), plutosvg and plutovg
    // (MIT), with FreeType's BDF and PCF drivers and HarfBuzz's ms-use data under texts of their own,
    // and libSDL3.so carries yuv2rgb (BSD); the APK ships their licence texts, the same texts the
    // pinned checkout holds. The fonts' own OFL texts sit beside them.
    from(File(depsDir, "SDL_ttf/LICENSE.txt")) { into("app/assets/licenses"); rename { "SDL_ttf-LICENSE.txt" } }
    from(File(depsDir, "SDL_ttf/external/freetype/LICENSE.TXT")) { into("app/assets/licenses"); rename { "FreeType-LICENSE.TXT" } }
    from(File(depsDir, "SDL_ttf/external/freetype/docs/FTL.TXT")) { into("app/assets/licenses"); rename { "FreeType-FTL.TXT" } }
    from(File(depsDir, "SDL_ttf/external/harfbuzz/COPYING")) { into("app/assets/licenses"); rename { "HarfBuzz-COPYING" } }
    from(File(depsDir, "SDL_ttf/external/plutosvg/LICENSE")) { into("app/assets/licenses"); rename { "plutosvg-LICENSE" } }
    from(File(depsDir, "SDL_ttf/external/plutovg/LICENSE")) { into("app/assets/licenses"); rename { "plutovg-LICENSE" } }
    from(File(depsDir, "SDL/src/video/yuv2rgb/LICENSE")) { into("app/assets/licenses"); rename { "yuv2rgb-LICENSE" } }
    from(File(depsDir, "SDL_ttf/external/freetype/src/bdf/README")) { into("app/assets/licenses"); rename { "FreeType-bdf-README" } }
    from(File(depsDir, "SDL_ttf/external/freetype/src/pcf/README")) { into("app/assets/licenses"); rename { "FreeType-pcf-README" } }
    from(File(depsDir, "SDL_ttf/external/harfbuzz/src/ms-use/COPYING")) { into("app/assets/licenses"); rename { "HarfBuzz-ms-use-COPYING" } }
    // The project's licence text (the GNU GPL version 3, under which the whole program is
    // distributed; the project's own files are GPL-3.0-or-later, NOTICE.md), notices and credits
    // go with every APK, as they go with the Windows ZIP, byte for byte as the repository holds
    // them (#4541).
    from(File(repoRoot, "LICENSE")) { into("app/assets/licenses") }
    from(File(repoRoot, "NOTICE.md")) { into("app/assets/licenses") }
    from(File(repoRoot, "CREDITS.md")) { into("app/assets/licenses") }
    from(File(projectNotices, "THIRD_PARTY_NOTICES")) { into("app/assets/licenses/THIRD_PARTY_NOTICES") }
    from(File(playerRoot, "assets/music/launcher/ChillLofi.ogg")) { into("app/assets/music/launcher") }
    from(File(playerRoot, "assets/music/launcher/PROVENANCE.md")) { into("app/assets/music/launcher") }
    from(File(playerRoot, "assets/redump")) { into("app/assets/redump") }
    // TitleActivity runs from the app files directory. The runtime loads these
    // tables there, including when the PC-built library lives in a package.
    from(File(repoRoot, "assets/enhancements")) {
        include("*-60hz.json", "*-cull.json")
        into("app/assets/enhancements")
    }
    from(vfpuTables) { into("app/assets/vfpu") }
    for (title in titles) {
        from(title.image) { into("app/titles/${title.id}"); rename { "${title.id}_image.bin" } }
        from(File(title.dir, "package.json")) { into("app/titles/${title.id}") }
    }
    // Each package's completion-manifest.json and exactly the files it lists (the launcher
    // validates each), its disc image, and the demos' notices; nothing else under nk.demos.
    demos?.let { root -> from(File(root, "THIRD_PARTY_NOTICES")) { into("app/demos/THIRD_PARTY_NOTICES") } }
    for (demo in demoPackages) {
        from(demo.dir) {
            include(demo.listed + "completion-manifest.json")
            into("app/demos/packages/${demo.dir.name}")
        }
        from(File(demo.dir.parentFile.parentFile, "images/${demo.dir.name}.iso")) { into("app/demos/images") }
    }
}

dependencies {
    constraints {
        // AGP resolves lint's Maven tools separately from its buildscript classpath.
        rootProject.buildscript.configurations.getByName("classpath")
            .dependencyConstraints.forEach { constraint ->
                add("androidLintTool", "${constraint.group}:${constraint.name}:${constraint.version}")
            }
    }
}

android {
    namespace = "io.github.jstar269.nakagawa"
    compileSdk {
        version = release(37) { minorApiLevel = 2 }
    }
    ndkVersion = "30.0.16248370"
    buildToolsVersion = "37.0.0"

    defaultConfig {
        applicationId = if (nightly == null) "io.github.jstar269.nakagawa" else "io.github.jstar269.nakagawa.nightly"
        manifestPlaceholders["appLabel"] = if (nightly == null) "@string/app_name" else "Nakagawa Nightly"
        manifestPlaceholders["launcherLabel"] = if (nightly == null) "@string/launcher_label" else "Nakagawa Nightly"
        testInstrumentationRunner = "io.github.jstar269.nakagawa.PickerTest"
        // API 30 (Android 11) is the supported minimum (#5129). API 29 already gave ELF TLS for
        // the runtime's _Thread_local state and Vulkan 1.1 on 64-bit devices. A title library still links for API 29
        // (tools/nk_cli.py ANDROID_TITLE_API), which every such device provides. 32-bit ABIs
        // are out of scope (#360).
        minSdk = 30
        targetSdk = 37
        versionCode = nightly?.let { nightlyVersionCode(it) } ?: androidVersionCode(playerVersion)
        versionName = nightly ?: playerVersion
        ndk {
            abiFilters += abis
        }
        externalNativeBuild {
            cmake {
                arguments += listOf(
                    "-DNK_ANDROID_DEPS_DIR=$depsDir",
                    depsFetchFlag,
                    "-DNK_ANDROID_TITLES=$nativeTitleEntries",
                    // SDL3's HID layer and HarfBuzz are C++; each library links the static
                    // runtime, and no C++ type crosses a library boundary.
                    "-DANDROID_STL=c++_static",
                )
                targets += nativeTargets
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("CMakeLists.txt")
            version = "4.4.5"
        }
    }

    androidResources {
        // aapt's default pattern also leaves out every name starting with "." and every folder
        // starting with "_". A demo package lists such files (.game-inputs and the build's other
        // stamps) in its completion manifest, and the launcher refuses a package missing any of
        // them; only version-control and editor files stay out.
        ignoreAssetsPattern = "!.svn:!.git:!.ds_store:!*.scc:!CVS:!thumbs.db:!picasa.ini:!*~"
    }

    sourceSets {
        getByName("main") {
            java.directories.add("$depsDir/SDL/android-project/app/src/main/java")
            assets.directories.add(bundledAssets.path)
            if (toolchain != null) {
                // jniLibs/arm64-v8a/libnk_*.so and the CPython libraries; assets/toolchain/.
                jniLibs.directories.add(File(toolchain, "jniLibs").path)
                assets.directories.add(File(toolchain, "assets").path)
                // build-tree.tar and sdl3-include.tar (stageBuildTree).
                assets.directories.add(toolchainBuildTreeAssets.path)
            }
        }
    }

    packaging {
        jniLibs {
            // Extracted to the native library folder, so the launcher can name a title's library
            // by path (as the desktop names an executable), and so the toolchain's programs
            // (libnk_clang.so and the rest) can be executed from there.
            useLegacyPackaging = true
            // The toolchain's libraries ship as staged: its own are linked stripped, with a build
            // ID that names those bytes, and CPython's are the release's. The NDK strip would
            // rewrite them.
            toolchain?.let { dir ->
                File(dir, "jniLibs/arm64-v8a").listFiles()?.forEach { keepDebugSymbols += "**/${it.name}" }
            }
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    // Only when the builder names a release keystore (releaseSigning, above); otherwise there is no
    // signing configuration and the release APK is unsigned.
    signingConfigs {
        releaseSigning?.let { signing ->
            create("nkRelease") {
                storeFile = signing.storeFile
                storePassword = signing.storePassword
                keyAlias = signing.keyAlias
                keyPassword = signing.keyPassword
            }
        }
    }

    buildTypes {
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = releaseSigning?.let { signingConfigs.getByName("nkRelease") }
        }
    }
}

tasks.named("preBuild") {
    dependsOn(fetchNativeDeps, stageBundledAssets)
    stageBuildTree?.let { dependsOn(it) }
}
