/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
** SDL3Main.cpp
**
** Entry point for POSIX/Emscripten builds using SDL3 windowing and modular graphics drivers.
**
** TheSuperHackers @feature CnC_Generals_Linux 07/02/2026
** Entry point replaces WinMain() for Linux builds.
** Instantiates SDL3GameEngine and calls GameMain().
*/

#ifndef _WIN32

// SYSTEM INCLUDES
#include <SDL3/SDL.h>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
// GeneralsX @build FadiLabib 06/07/2026 On iOS and Android, SDL owns the app
// lifecycle: SDL_main.h renames main() to SDL_main, which SDL's bootstrap
// (UIApplicationMain / SDLActivity JNI) invokes.
#include <SDL3/SDL_main.h>
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#include <cerrno>
#include <sys/stat.h>
#include <fcntl.h>
#include <filesystem>
#include <string>
#elif defined(__ANDROID__)
// GeneralsX @build FadiLabib 06/07/2026 Android bootstrap needs cerrno for strerror(errno) in chdir() diagnostics.
#include <cerrno>
// GeneralsX @feature FadiLabib 06/07/2026 stderr/stdout -> logcat pump (see main()).
#include <android/log.h>
#include <pthread.h>
#include <cstdint>
// GeneralsX @feature FadiLabib 07/07/2026 Turnip-via-adrenotools driver staging.
// dladdr() locates the APK nativeLibraryDir; sys/stat + fcntl copy the driver.
#include <dlfcn.h>
#include <sys/stat.h>
#include <fcntl.h>
#endif
#endif
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <unistd.h>   // _exit()

// USER INCLUDES (match WinMain.cpp pattern)
#include "Lib/BaseType.h"
#include "Common/CommandLine.h"
#include "Common/CriticalSection.h"
#include "Common/GlobalData.h"
#include "Common/GameEngine.h"
#include "Common/GameMemory.h"
#include "Common/Debug.h"
#include "Common/OptionPreferences.h"
#include "Common/version.h"  // GeneralsX @bugfix BenderAI 14/02/2026 Version class + TheVersion extern
#include "BuildVersion.h"
#include "GeneratedVersion.h"
#include "Platform/PlatformInput.h"
#include "Platform/PlatformWindow.h"
#include "GraphicsDriver/GraphicsDriver.h"

// CRITICAL SECTIONS (Linux needs these too)
static CriticalSection critSec1;
static CriticalSection critSec2;
static CriticalSection critSec3;
static CriticalSection critSec4;

// GLOBAL COMMAND LINE ARGUMENTS
// TheSuperHackers @build felipebraz 13/02/2026
// Store argc/argv from main() for use by CommandLine.cpp parseCommandLine() on Linux
// Windows provides these automatically; Linux needs explicit globals
int __argc = 0;          ///< global argument count
char** __argv = nullptr; ///< global argument vector

// GLOBAL WINDOW HANDLE
// TheSuperHackers @build felipebraz 13/02/2026
// ApplicationHWnd is declared extern in GeneralsMD/Code/Main/WinMain.h
// On Linux, we cast SDL_Window* to HWND type for compatibility
HWND ApplicationHWnd = nullptr;  ///< our application window handle

// GAME TEXT FILE PATHS
// TheSuperHackers @build felipebraz 13/02/2026
// GameText.cpp uses these paths to load CSF and STR files (game localization)
// Format %s is replaced with language code in GameTextManager::init()
// GeneralsX @bugfix BenderAI 13/02/2026 - Fix case-sensitivity on Linux (generals.csf vs Generals.csf)
const Char *g_csfFile = "data/%s/generals.csf";  ///< CSF file path (lowercase for Linux compatibility)
const Char *g_strFile = "data/Generals.str";     ///< STR file path

// Extern declarations (from GameMain.cpp)
extern Int GameMain();

#if defined(__ANDROID__)
// GeneralsX @feature FadiLabib 06/07/2026
// On Android an app's stdout/stderr are discarded by the runtime — SDL does NOT
// route them to logcat. The engine's completion marker ("GameMain() returned
// with code N", stderr) and the headless replay progress ("Simulating Replay",
// "Elapsed/Game Time", "Simulation of all replays completed", stdout) would all
// vanish, leaving on-device runs (headless replay harness now, renderer
// bring-up later) blind. This pump reads the write end of a pipe that stdout and
// stderr are dup2'd onto and forwards each line to __android_log_write under a
// stable tag, so `adb logcat -s GeneralsX` shows the full engine output.
// GeneralsX @feature FadiLabib 07/07/2026 Filter boot-time trace spam from logcat (GENERALSX_VERBOSE disables).
// The [INI]/[SUBSYS]/[GX-ISSUE144] fprintf traces flood logcat for ~40 s per boot.
// Returns true when a line is this high-volume boot trace and should be dropped.
// Error-ish lines (err:/warn:/ERROR/FATAL, including DXVK's own) are ALWAYS kept so
// real diagnostics can never be swallowed by the filter. Cheap, allocation-free:
// skip leading whitespace, then a couple of prefix compares on the per-line path.
static bool gxIsBootTraceSpam(const char *line)
{
	while (*line == ' ' || *line == '\t') ++line;
	// Safety first: never drop error/warn lines even if a prefix somehow matches.
	if (strncmp(line, "err:", 4) == 0 ||
	    strncmp(line, "warn:", 5) == 0 ||
	    strncmp(line, "ERROR", 5) == 0 ||
	    strncmp(line, "FATAL", 5) == 0) {
		return false;
	}
	return strncmp(line, "[INI]", 5) == 0
	    || strncmp(line, "[SUBSYS]", 8) == 0
	    || strncmp(line, "[GX-ISSUE144]", 13) == 0;
}

static void *gxLogcatPump(void *arg)
{
	const int readFd = (int)(intptr_t)arg;
	char line[1024];
	size_t len = 0;
	char chunk[512];
	ssize_t n;
	// GeneralsX @feature FadiLabib 07/07/2026 Read the verbose gate ONCE. Unset
	// (default) = filter boot-trace spam; set = full firehose for debugging.
	const bool verbose = (getenv("GENERALSX_VERBOSE") != nullptr);
	while ((n = read(readFd, chunk, sizeof(chunk))) > 0) {
		for (ssize_t i = 0; i < n; ++i) {
			const char c = chunk[i];
			if (c == '\n' || len == sizeof(line) - 1) {
				line[len] = '\0';
				if (verbose || !gxIsBootTraceSpam(line)) {
					__android_log_write(ANDROID_LOG_INFO, "GeneralsX", line);
				}
				len = 0;
				if (c != '\n') {
					line[len++] = c;  // carry the char that overflowed the buffer
				}
			} else {
				line[len++] = c;
			}
		}
	}
	if (len > 0) {
		line[len] = '\0';
		if (verbose || !gxIsBootTraceSpam(line)) {
			__android_log_write(ANDROID_LOG_INFO, "GeneralsX", line);
		}
	}
	return nullptr;
}

// GeneralsX @feature FadiLabib 06/07/2026 Redirect stdout+stderr to logcat.
// Must run before any fprintf/printf in main() so the bootstrap diagnostics are
// captured too. Idempotent-safe: called once from main().
static void gxRedirectStdioToLogcat()
{
	int pipeFd[2];
	if (pipe(pipeFd) != 0) {
		return;  // best-effort; leave stdio as-is if the pipe can't be made
	}

	// GeneralsX @bugfix FadiLabib 06/07/2026 Fail-safe redirect.
	// If the pump thread never starts (or a dup2 fails), nothing drains the read
	// end while stdout/stderr point at the write end — the 64KB pipe fills and the
	// FIRST printf/fprintf past that blocks forever, hanging the whole engine.
	// Save the real stdout/stderr first so we can undo the redirect and fall back
	// to (Android-dropped, but non-blocking) default stdio on any failure.
	const int savedStdout = dup(STDOUT_FILENO);
	const int savedStderr = dup(STDERR_FILENO);

	// stdout line-buffered, stderr unbuffered so a crash still flushes its tail.
	setvbuf(stdout, nullptr, _IOLBF, 0);
	setvbuf(stderr, nullptr, _IONBF, 0);

	bool ok = (dup2(pipeFd[1], STDOUT_FILENO) != -1)
	       && (dup2(pipeFd[1], STDERR_FILENO) != -1);

	pthread_t pumpThread;
	if (ok && pthread_create(&pumpThread, nullptr, gxLogcatPump, (void *)(intptr_t)pipeFd[0]) == 0) {
		pthread_detach(pumpThread);
		close(pipeFd[1]);            // pump owns the read end; writer fd stays live via dup2'd 1/2
		if (savedStdout != -1) close(savedStdout);
		if (savedStderr != -1) close(savedStderr);
	} else {
		// No drainer: restore the original fds so writes never block on a full pipe,
		// then close both pipe ends. Logging silently reverts to default; engine runs.
		if (savedStdout != -1) { dup2(savedStdout, STDOUT_FILENO); close(savedStdout); }
		if (savedStderr != -1) { dup2(savedStderr, STDERR_FILENO); close(savedStderr); }
		close(pipeFd[0]);
		close(pipeFd[1]);
	}
}

// GeneralsX @feature FadiLabib 07/07/2026 Stage the bundled Mesa Turnip driver and
// point DXVK's Vulkan loader at it via adrenotools. WHY: the stock Qualcomm driver
// on the Adreno 650 only exposes Vulkan 1.1, which DXVK 2.6 rejects ("Skipping
// Vulkan 1.1 adapter" -> "No adapters found. A Vulkan 1.3 capable driver is
// required"). Turnip (Mesa, freedreno) implements Vulkan 1.3+ for Adreno 6xx.
//
// adrenotools requires: (a) its hook libs (libhook_impl.so / libmain_hook.so) in
// the APK nativeLibraryDir, and (b) the custom driver in a PRIVATE, non-sdcard dir
// that dlopen trusts (not world-writable). We bundle the driver as the jniLib
// libvulkan_freedreno.so (so Android extracts it to nativeLibraryDir), then copy it
// once into the app's internal files dir under its real name, and export the three
// env vars the DXVK loader (vulkan_loader.cpp adrenotools branch) reads.
//
// nativeLibraryDir is discovered with dladdr() on this function — it lives in
// libmain.so, which sits in nativeLibraryDir alongside the hook libs.
static bool gxCopyFile(const char *src, const char *dst)
{
	int in = open(src, O_RDONLY);
	if (in < 0) {
		fprintf(stderr, "WARNING: Turnip: open(%s) failed: %s\n", src, strerror(errno));
		return false;
	}
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (out < 0) {
		fprintf(stderr, "WARNING: Turnip: open(%s) for write failed: %s\n", dst, strerror(errno));
		close(in);
		return false;
	}
	char buf[65536];
	ssize_t n;
	bool ok = true;
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		ssize_t off = 0;
		while (off < n) {
			ssize_t w = write(out, buf + off, (size_t)(n - off));
			if (w <= 0) { ok = false; break; }
			off += w;
		}
		if (!ok) break;
	}
	if (n < 0) ok = false;
	close(in);
	close(out);
	return ok;
}

// GeneralsX @patch KLCLAU 08/31/2026 — Adreno 8xx (Snapdragon 8 Elite /
// 8 Elite Gen 5, Galaxy S25/S26) stock-driver fallback. The bundled Turnip is
// built for Adreno 6xx/7xx only (vulkan.ad07xx.so) and enumerates ZERO physical
// devices on an Adreno 840 -> DXVK throws "DxvkInstance::enumAdapters: Failed to
// enumerate adapters" and the app dies. The stock Qualcomm driver on 8xx already
// exposes Vulkan 1.3 + textureCompressionBC, so Turnip is neither needed nor
// usable there (renderer-research doc "rung 1"). Parse the Adreno model number
// from kgsl sysfs and skip Turnip for series >= 8. GENERALSX_NO_TURNIP forces it.
static int gxAdrenoSeries()
{
	FILE *f = fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r");
	if (!f)
		return 0;
	char buf[64] = {0};
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	if (n == 0)
		return 0;
	// e.g. "Adreno840v2acd" -> 840 -> series 8
	const char *p = strstr(buf, "Adreno");
	if (!p)
		return 0;
	p += 6;
	int num = 0;
	while (*p >= '0' && *p <= '9') {
		num = num * 10 + (*p - '0');
		p++;
	}
	if (num >= 100)
		return num / 100;   // 840 -> 8, 750 -> 7, 660 -> 6
	return num;                  // already a bare series digit
}

static void gxSetupTurnipDriver()
{
	// Driver soname as it ships in the adrenotools package meta.json. adrenotools
	// dlopens this exact filename from GENERALSX_TURNIP_DRIVER_DIR.
	static const char *DRIVER_NAME = "vulkan.ad07xx.so";
	// The jniLib we ship the Turnip .so as (Android only extracts lib*.so names).
	static const char *BUNDLED_SONAME = "libvulkan_freedreno.so";

	if (getenv("GENERALSX_NO_TURNIP")) {
		fprintf(stderr, "INFO: Turnip: GENERALSX_NO_TURNIP set — using stock Vulkan driver\n");
		return;
	}
	const int adrenoSeries = gxAdrenoSeries();
	if (adrenoSeries >= 8) {
		fprintf(stderr, "INFO: Turnip: Adreno %dxx detected — bundled Turnip (ad07xx) does not "
		        "support it; using stock Vulkan driver (Vulkan 1.3 + BCn native)\n", adrenoSeries);
		return;
	}

	// 1) nativeLibraryDir: the directory containing this very .so (libmain.so).
	Dl_info info;
	if (dladdr(reinterpret_cast<void *>(&gxSetupTurnipDriver), &info) == 0 || info.dli_fname == nullptr) {
		fprintf(stderr, "WARNING: Turnip: dladdr failed; cannot locate nativeLibraryDir — stock driver will be used\n");
		return;
	}
	char nativeLibDir[1024];
	snprintf(nativeLibDir, sizeof(nativeLibDir), "%s", info.dli_fname);
	if (char *slash = strrchr(nativeLibDir, '/')) {
		*slash = '\0';
	}

	// 2) Private files dir (dlopen-trusted, not sdcard) to hold the copied driver.
	const char *filesDir = SDL_GetAndroidInternalStoragePath();
	if (filesDir == nullptr) {
		fprintf(stderr, "WARNING: Turnip: internal storage path unavailable — stock driver will be used\n");
		return;
	}

	char srcPath[1024];
	char dstPath[1024];
	snprintf(srcPath, sizeof(srcPath), "%s/%s", nativeLibDir, BUNDLED_SONAME);
	snprintf(dstPath, sizeof(dstPath), "%s/%s", filesDir, DRIVER_NAME);

	if (access(srcPath, R_OK) != 0) {
		fprintf(stderr, "WARNING: Turnip: bundled driver %s not found (%s) — stock driver will be used\n",
		        BUNDLED_SONAME, strerror(errno));
		return;
	}

	// Copy once; refresh if the bundled driver changed size (e.g. after an update).
	struct stat srcStat{}, dstStat{};
	const bool haveDst = (stat(dstPath, &dstStat) == 0);
	const bool haveSrc = (stat(srcPath, &srcStat) == 0);
	if (!haveDst || !haveSrc || srcStat.st_size != dstStat.st_size) {
		if (!gxCopyFile(srcPath, dstPath)) {
			fprintf(stderr, "WARNING: Turnip: failed to stage driver to %s — stock driver will be used\n", dstPath);
			return;
		}
		fprintf(stderr, "INFO: Turnip: staged driver -> %s (%lld bytes)\n",
		        dstPath, (long long)srcStat.st_size);
	} else {
		fprintf(stderr, "INFO: Turnip: driver already staged at %s\n", dstPath);
	}

	// 3) Export the loader contract. DRIVER_DIR MUST end with '/': adrenotools
	// stat()s customDriverDir + customDriverName by string concatenation.
	char driverDir[1024];
	snprintf(driverDir, sizeof(driverDir), "%s/", filesDir);
	setenv("GENERALSX_ADRENOTOOLS_HOOK_DIR", nativeLibDir, 1);
	setenv("GENERALSX_TURNIP_DRIVER_DIR", driverDir, 1);
	setenv("GENERALSX_TURNIP_DRIVER_NAME", DRIVER_NAME, 1);
	fprintf(stderr, "INFO: Turnip: adrenotools env set (hookLibDir=%s driverDir=%s name=%s)\n",
	        nativeLibDir, driverDir, DRIVER_NAME);
}
#endif // __ANDROID__

/**
 * CreateGameEngine
 *
 * Factory function for SDL3GameEngine on Linux.
 * Called by GameMain() to instantiate platform-specific engine.
 *
 * @return SDL3GameEngine instance
 */
GameEngine *CreateGameEngine(void)
{
	fprintf(stderr, "INFO: CreateGameEngine() - Creating SDL3GameEngine for Linux\n");
	return GeneralsX::Platform::createGameEngine();
}

/**
 * main
 *
 * Linux entry point (replaces WinMain on Windows).
 * Initializes subsystems and calls GameMain().
 *
 * @param argc Command line argument count
 * @param argv Command line arguments
 * @return Exit code (0 = success)
 */
int main(int argc, char* argv[])
{
	int exitcode = 1;

	// TheSuperHackers @build felipebraz 13/02/2026
	// Store command line arguments in globals for CommandLine.cpp parser
	__argc = argc;
	__argv = argv;

#if defined(__ANDROID__)
	// GeneralsX @feature FadiLabib 06/07/2026 Route stdout/stderr to logcat FIRST,
	// before any diagnostic below, so the whole on-device run is visible via
	// `adb logcat -s GeneralsX` (Android otherwise discards app stdio).
	gxRedirectStdioToLogcat();

	// GeneralsX @feature FadiLabib 06/07/2026 Android bootstrap.
	// The engine resolves ALL game data relative to the working directory
	// (see StdLocalFileSystem); assets are pushed to /sdcard/GeneralsZH by
	// scripts/build/android/push-assets-android.sh (targetSdk 29 +
	// requestLegacyExternalStorage keeps that path readable).
	// HOME must exist because GlobalData's user-data path and the registry
	// shim derive from it on the POSIX branch; Android doesn't set it.
	{
		static const char *GX_ANDROID_ASSET_DIR = "/sdcard/GeneralsZH";
		const char *internal = SDL_GetAndroidInternalStoragePath();
		if (internal != nullptr) {
			setenv("HOME", internal, 0);
			setenv("XDG_DATA_HOME", internal, 0);
		}
		if (chdir(GX_ANDROID_ASSET_DIR) != 0) {
			fprintf(stderr, "FATAL: chdir(%s) failed: %s — push assets first "
			        "(scripts/build/android/push-assets-android.sh)\n",
			        GX_ANDROID_ASSET_DIR, strerror(errno));
			return 1;
		}
		fprintf(stderr, "INFO: Android working directory: %s, HOME=%s\n",
		        GX_ANDROID_ASSET_DIR, internal ? internal : "<unset>");
	}

	// GeneralsX @feature FadiLabib 07/07/2026 Stage Turnip + set the adrenotools env
	// BEFORE any Vulkan load (SDL_Vulkan_LoadLibrary below, and DXVK's own loader when
	// the d3d8 device is created). Gives DXVK a Vulkan 1.3 adapter instead of the
	// stock Adreno 1.1 driver it rejects.
	gxSetupTurnipDriver();
#endif

#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
	// Diagnostic capture: an icon-launched app's stderr goes nowhere we can read,
	// so mirror it to a file in Library/Caches (purgeable, not user-visible). This
	// lets us pull a full engine log after an on-device session — essential for
	// debugging mode-specific issues (e.g. Generals Challenge radar/scripts) that
	// only the user can reproduce. Pull with: devicectl ... copy from
	// Library/Caches/generals-stderr.log. Remove once the relevant bugs are fixed.
	{
		// Quiet DXVK at the source: the d3d8 layer's per-call warns (e.g. an
		// unimplemented render state set every frame) wrote hundreds of MB per
		// long session. The shipped dxvk.conf also sets logLevel=none; the env
		// covers modules that read it before the config.
		setenv("DXVK_LOG_LEVEL", "none", 0);
		const char *diagHome = getenv("HOME");
		if (diagHome != nullptr) {
			char diagPath[1024];
			char prevPath[1024];
			// Documents, not Library/Caches: Caches is purgeable (a device restart or
			// storage pressure can empty it), and Documents is user-reachable via the
			// Files app since the bundle enables UIFileSharingEnabled.
			snprintf(diagPath, sizeof(diagPath), "%s/Documents/generals-stderr.log", diagHome);
			// Keep the previous session's log: a session that ends in a memory kill
			// leaves no OS crash report, so the prior log is often the only evidence.
			snprintf(prevPath, sizeof(prevPath), "%s/Documents/generals-stderr-prev.log", diagHome);
			rename(diagPath, prevPath);
			// Filtered + capped sink instead of a raw freopen: per-frame debug spam
			// (upstream [GX-ISSUE144] font traces, [INI] loader traces, residual DXVK
			// warns) is dropped, and the file stops growing at 8 MB so a marathon
			// session cannot eat device storage. funopen() is fine here: this is
			// Darwin-only code.
			static int s_logFd = -1;
			s_logFd = open(diagPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (s_logFd >= 0) {
				static size_t s_logWritten = 0;
				FILE *sink = funopen(nullptr,
					nullptr,
					[](void *, const char *buf, int len) -> int {
						static const size_t kLogCap = 8u * 1024u * 1024u;
						if (s_logFd < 0) return len;
						if (len > 13 &&
						    (memcmp(buf, "[GX-ISSUE144]", 13) == 0 ||
						     memcmp(buf, "[INI] ", 6) == 0 ||
						     memcmp(buf, "warn:  D3D8De", 13) == 0)) {
							return len;  // drop known per-frame spam, report consumed
						}
						if (s_logWritten >= kLogCap) {
							// past the cap, still record errors — the tail of a dying
							// session is this log's whole reason to exist
							static bool s_capMarked = false;
							if (!s_capMarked) {
								s_capMarked = true;
								const char *mark = "[log capped: non-error lines dropped from here]\n";
								write(s_logFd, mark, strlen(mark));
							}
							if (len > 4 && (memcmp(buf, "err:", 4) == 0 ||
							                memcmp(buf, "ERROR", 5) == 0 ||
							                memcmp(buf, "FATAL", 5) == 0)) {
								write(s_logFd, buf, (size_t)len);
							}
							return len;
						}
						ssize_t w = write(s_logFd, buf, (size_t)len);
						if (w > 0) s_logWritten += (size_t)w;
						return len;
					},
					nullptr, nullptr);
				if (sink != nullptr) {
					*stderr = *sink;  // classic Darwin stderr swap; stderr is a FILE, not a macro here
					setvbuf(stderr, nullptr, _IOLBF, 0);  // line-buffered so a crash still flushes recent lines
				}
			}
		}
	}

	// The engine resolves all game data relative to the working directory.
	// Preferred layout: assets ship read-only INSIDE the signed app bundle
	// (<bundle>/GameData), the iOS-sanctioned home for app resources — the
	// install is then fully self-contained. Dev builds packaged without
	// assets fall back to the Documents folder (Files-app accessible).
	// User data (saves, Options.ini) always lives in Library/Application
	// Support via the engine's user-data path; never in the bundle.
	{
		const char *home = getenv("HOME");

		// <bundle>/GameData, derived from the executable path (argv[0])
		char bundleData[1024] = {0};
		if (argc > 0 && argv[0] != nullptr) {
			const char *slash = strrchr(argv[0], '/');
			if (slash != nullptr) {
				const size_t dirLen = (size_t)(slash - argv[0]);
				if (dirLen < sizeof(bundleData) - 16) {
					memcpy(bundleData, argv[0], dirLen);
					snprintf(bundleData + dirLen, sizeof(bundleData) - dirLen, "/GameData");
				}
			}
		}

		bool usingBundleData = false;
		if (bundleData[0] != '\0' && access(bundleData, R_OK) == 0) {
			if (chdir(bundleData) == 0) {
				usingBundleData = true;
				fprintf(stderr, "INFO: iOS working directory (bundle): %s\n", bundleData);
			}
		}
		if (!usingBundleData && home != nullptr) {
			char docs[1024];
			snprintf(docs, sizeof(docs), "%s/Documents", home);
			if (chdir(docs) != 0) {
				fprintf(stderr, "WARNING: chdir(%s) failed: %s\n", docs, strerror(errno));
			} else {
				fprintf(stderr, "INFO: iOS working directory (Documents): %s\n", docs);
			}
		}

		if (home != nullptr) {
			// Keep DXVK's shader cache in Library/Caches: purgeable under
			// storage pressure, excluded from iCloud backup, invisible in the
			// Files app. Must be set before the d3d8 dylib loads.
			char cacheDir[1024];
			snprintf(cacheDir, sizeof(cacheDir), "%s/Library/Caches", home);
			mkdir(cacheDir, 0755);
			setenv("DXVK_STATE_CACHE_PATH", cacheDir, 0);

			if (usingBundleData) {
				// Seed default settings on first run (full detail instead of the
				// 2003 auto-detect, which drops unknown GPUs to Low).
				char userDataDir[1024], optionsPath[1024];
				snprintf(userDataDir, sizeof(userDataDir),
				         "%s/Library/Application Support/GeneralsX/GeneralsZH", home);
				snprintf(optionsPath, sizeof(optionsPath), "%s/Options.ini", userDataDir);
				if (access(optionsPath, F_OK) != 0 && access("DefaultOptions.ini", R_OK) == 0) {
					std::error_code fsError;
					std::filesystem::create_directories(userDataDir, fsError);
					std::filesystem::copy_file("DefaultOptions.ini", optionsPath, fsError);
					if (!fsError) {
						fprintf(stderr, "INFO: Seeded default Options.ini\n");
					}
				}

				// One-time tidy-up: remove asset copies from Documents now that
				// the bundle carries them. Guarded by a sentinel so it truly runs
				// once — Documents is exposed via the Files app, and anything the
				// user places there later (mods, custom maps) must never be touched.
				// "Maps" is deliberately NOT in the list: it is where user maps live.
				char docs[1024];
				snprintf(docs, sizeof(docs), "%s/Documents", home);
				char sentinel[1024];
				snprintf(sentinel, sizeof(sentinel), "%s/.bundle-assets-tidied", docs);
				if (access(sentinel, F_OK) != 0) {
					std::error_code fsError;
					for (const auto &entry : std::filesystem::directory_iterator(docs, fsError)) {
						const std::string name = entry.path().filename().string();
						const bool isShippedAsset =
							(name.size() > 4 && name.compare(name.size() - 4, 4, ".big") == 0) ||
							name == "Data" || name == "Window" || name == "ZH_Generals" ||
							name == "fonts" || name == "_CommonRedist" ||
							name == "dxvk.conf" || name == "GeneralsXZH.dxvk-cache" ||
							name == "GeneralsXZH_d3d9.log";
						if (isShippedAsset) {
							fprintf(stderr, "INFO: tidy-up removing shipped asset copy: %s\n", name.c_str());
							std::error_code removeError;
							std::filesystem::remove_all(entry.path(), removeError);
						}
					}
					if (!fsError) {  // a failed scan must retry next launch, not fail closed forever
						FILE *s = fopen(sentinel, "w");
						if (s) fclose(s);
					}
				}
			}
		}
	}
#endif

	fprintf(stderr, "=================================================\n");
	fprintf(stderr, " Command & Conquer Generals: Zero Hour\n");
	fprintf(stderr, " SDL3 Modular Graphics & Audio Build\n");
	fprintf(stderr, "=================================================\n\n");

	try {
		// Initialize critical sections (required by game engine)
		TheAsciiStringCriticalSection = &critSec1;
		TheUnicodeStringCriticalSection = &critSec2;
		TheDmaCriticalSection = &critSec3;
		TheMemoryPoolCriticalSection = &critSec4;

		// Initialize memory manager early (required by NEW operator)
		initMemoryManager();

		// GeneralsX @bugfix BenderAI 14/02/2026 Initialize Version singleton
		// GameEngine::init() calls updateWindowTitle() which uses TheVersion
		// Must be created before GameMain() to avoid nullptr dereference
		TheVersion = NEW Version;
		// GeneralsX @bugfix Mr. Meeseeks 27/12/2026 Populate TheVersion from generated version headers to match WinMain.cpp (issue #528).
		TheVersion->setVersion(VERSION_MAJOR, VERSION_MINOR, VERSION_BUILDNUM, VERSION_LOCALBUILDNUM,
			AsciiString(VERSION_BUILDUSER), AsciiString(VERSION_BUILDLOC),
			AsciiString(__TIME__), AsciiString(__DATE__));

		// Parse command line (CommandLine class handles argc/argv internally)
		// TheSuperHackers @build felipebraz 10/02/2026 Phase 1.5
		// Store argc/argv for CommandLine parser to access via _NSGetArgc/_NSGetArgv or /proc/self/cmdline
		// For now, let CommandLine::parseCommandLineForStartup() handle this
		CommandLine::parseCommandLineForStartup();

		// GeneralsX @bugfix Copilot 17/05/2026 Skip SDL3 window bootstrap for CLI/headless replay execution.
#if defined(__EMSCRIPTEN__)
		setenv("CNC_GENERALS_ZH_PATH", "/GeneralsZH", 0);
		setenv("CNC_GENERALS_PATH", "/Generals", 0);
#endif
		const bool isHeadlessMode = (TheGlobalData != nullptr && TheGlobalData->m_headless);
		if (isHeadlessMode) {
			fprintf(stderr, "INFO: Headless mode detected, skipping SDL3 video/graphics window initialization\n");
		} else {

#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
		// All mouse events are synthesized by the gesture translator in
		// SDL3GameEngine.cpp; SDL's automatic touch->mouse synthesis would
		// double-deliver finger 1 and fight the two-finger pan logic.
		SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
#endif
#if defined(__ANDROID__)
		// GeneralsX @android FadiLabib 07/07/2026 - Defer DXVK surface creation until
		// first Present (ANativeWindow allows only one producer) and force 16x AF.
		setenv("DXVK_CONFIG", "d3d9.deferSurfaceCreation = True;d3d9.samplerAnisotropy = 16", 0);
#endif
		if (TheGlobalData != nullptr && !TheGlobalData->getPath_UserData().isEmpty()) {
			OptionPreferences prefs;
			GeneralsX::Graphics::setConfiguredGraphicsDriver(prefs.getGraphicsDriver().str());
		}

		GeneralsX::Platform::WindowInitConfig windowConfig;
		windowConfig.title = "Command & Conquer Generals: Zero Hour";
		windowConfig.width = 1024;
		windowConfig.height = 768;
		windowConfig.initAudioSubsystem = true;
		windowConfig.preInitDrivers = true;
#if defined(__ANDROID__)
		windowConfig.showSplashOnInit = false;
#else
		windowConfig.showSplashOnInit = true;
#endif
		if (!GeneralsX::Platform::initializeWindow(windowConfig, reinterpret_cast<void **>(&ApplicationHWnd))) {
			return 1;
		}

#if (defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
		// Match the game's internal resolution to the device screen's aspect ratio.
		{
			bool userSetRes = false;
			for (int i = 1; i < __argc; ++i) {
				if (strcmp(__argv[i], "-xres") == 0 || strcmp(__argv[i], "-yres") == 0) {
					userSetRes = true;
					break;
				}
			}
			int winW = 0, winH = 0;
#if defined(__ANDROID__)
			if (const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay())) {
				winW = dm->w > dm->h ? dm->w : dm->h;
				winH = dm->w > dm->h ? dm->h : dm->w;
			}
#else
			SDL_GetWindowSizeInPixels(TheSDL3Window, &winW, &winH);
#endif
			if (!userSetRes && winW > 0 && winH > 0 && winW > winH) {
				static char xresVal[16], yresVal[16];
				static char xresFlag[] = "-xres";
				static char yresFlag[] = "-yres";
				const int yres = winH;
				int xres = winW;
				xres &= ~1;
				snprintf(xresVal, sizeof(xresVal), "%d", xres);
				snprintf(yresVal, sizeof(yresVal), "%d", yres);

				static char* newArgv[64];
				int n = 0;
				for (int i = 0; i < __argc && n < 59; ++i) {
					newArgv[n++] = __argv[i];
				}
				newArgv[n++] = xresFlag;
				newArgv[n++] = xresVal;
				newArgv[n++] = yresFlag;
				newArgv[n++] = yresVal;
				newArgv[n] = nullptr;
				__argv = newArgv;
				__argc = n;
				fprintf(stderr, "INFO: internal resolution set to %sx%s (screen %dx%d)\n",
				        xresVal, yresVal, winW, winH);
			}
		}
#endif
		}

		// Call cross-platform game entry point
		exitcode = GameMain();

		fprintf(stderr, "INFO: GameMain() returned with code %d\n", exitcode);

	} catch (const std::exception& e) {
		fprintf(stderr, "FATAL: Unhandled exception in main(): %s\n", e.what());
		exitcode = 1;
	} catch (...) {
		fprintf(stderr, "FATAL: Unknown exception in main()\n");
		exitcode = 1;
	}

	// Cleanup SDL3 resources
	GeneralsX::Platform::shutdownWindow(reinterpret_cast<void **>(&ApplicationHWnd));

	// GeneralsX @bugfix BenderAI 14/02/2026 Cleanup Version singleton
	if (TheVersion) {
		delete TheVersion;
		TheVersion = nullptr;
	}

	// GeneralsX @bugfix BenderAI 19/02/2026 Shutdown memory manager BEFORE nulling critical
	// sections. Without this, global pool destructors (ObjectPoolClass) crash during atexit()
	// because they call ::operator delete after the memory manager is already gone (SIGSEGV).
	// Matches WinMain.cpp cleanup order: TheVersion -> shutdownMemoryManager -> null critSecs.
	shutdownMemoryManager();

	// Cleanup critical sections (after memory manager, which may use them during shutdown)
	TheAsciiStringCriticalSection = nullptr;
	TheUnicodeStringCriticalSection = nullptr;
	TheDmaCriticalSection = nullptr;
	TheMemoryPoolCriticalSection = nullptr;

	fprintf(stderr, "\nExiting with code %d\n", exitcode);

#if defined(__ANDROID__)
	// GeneralsX @feature FadiLabib 06/07/2026 Robust completion signal for the
	// headless-replay harness: logcat can be racy to poll (buffer wrap, tag
	// filtering), so also drop the final exit code into a file the harness reads
	// back with a single `adb shell cat`. Placed here (after the try/catch) so it
	// captures the exception path too. Written next to the assets, which the
	// process already chdir'd into and can write (legacy external storage).
	{
		FILE *rc = fopen("/sdcard/GeneralsZH/last-run-exitcode.txt", "w");
		if (rc != nullptr) {
			fprintf(rc, "%d\n", exitcode);
			fclose(rc);
		}
	}
#endif

	// GeneralsX @bugfix BenderAI 25/02/2026 — use _exit() to skip C++ global destructors.
	// On macOS, __cxa_finalize_ranges runs ObjectPoolClass<X,256> global dtors after main() returns.
	// Those dtors crash with a corrupted BlockListHead (SIGSEGV at 0x4ade32ec4ade0018) because
	// pool block memory was already reused/overwritten during game shutdown.
	// Windows never had this problem — ExitProcess() terminates without running C++ global dtors.
	// _exit() matches that behavior. Explicit cleanup already done above (SDL_Quit, shutdownMemoryManager).
	_exit(exitcode);
}

#endif // !_WIN32
