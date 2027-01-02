/*
 * main.cpp - just main.cpp which is starting up app...
 *
 * Copyright (c) 2004-2014 Tobias Doerffel <tobydox/at/users.sourceforge.net>
 * Copyright (c) 2012-2013 Paul Giblock    <p/at/pgiblock.net>
 *
 * This file is part of LMMS - https://lmms.io
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this program (see COPYING); if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA.
 *
 */

#include "lmmsconfig.h"
#include "lmmsversion.h"
#include "versioninfo.h"

#include <csignal> // To register the signal handler
#include <string>
#include <string_view>
#include <utility>

#include <QDebug>
#include <QFileInfo>
#include <QLocale>
#include <QTimer>
#include <QTranslator>
#include <QApplication>
#include <QMessageBox>
#include <QPushButton>
#include <QTextStream>

#ifdef LMMS_BUILD_WIN32
#include <windows.h>
#endif

#ifdef LMMS_HAVE_PROCESS_H
#include <process.h>
#endif

#ifdef LMMS_HAVE_UNISTD_H
#include <unistd.h>
#endif

#ifdef LMMS_HAVE_SYS_PRCTL_H
#include <sys/prctl.h>
#endif

#ifdef LMMS_DEBUG_FPE
#include <fenv.h> // For feenableexcept
#include <execinfo.h> // For backtrace and backtrace_symbols_fd
#include <unistd.h> // For STDERR_FILENO
#endif

#include "MainApplication.h"
#include "ConfigManager.h"
#include "DataFile.h"
#include "NotePlayHandle.h"
#include "embed.h"
#include "Engine.h"
#include "GuiApplication.h"
#include "Hardware.h"
#include "ImportFilter.h"
#include "MainWindow.h"
// #include "MixHelpers.h"
#include "OutputSettings.h"
#include "ProjectRenderer.h"
#include "RenderManager.h"
#include "Song.h"

#define badusage(FMT, ...) do { std::fprintf(stderr, FMT "\n" __VA_OPT__(,) __VA_ARGS__); exit(2); } while (0)

#ifdef LMMS_DEBUG_FPE
void sigfpeHandler(int signum)
{
	// Get a back trace
	void *array[10];
	size_t size;

	// get void*'s for all entries on the stack
	size = backtrace(array, 10);

	backtrace_symbols_fd(array, size, STDERR_FILENO);

	// cleanup and close up stuff here
	// terminate program
	exit(signum);
}
#endif

#ifdef LMMS_BUILD_WIN32
// Workaround for old MinGW
#ifdef __MINGW32__
extern "C" _CRTIMP errno_t __cdecl freopen_s(FILE** _File,
	const char *_Filename, const char *_Mode, FILE *_Stream);
#endif

// For qInstallMessageHandler
void consoleMessageHandler(QtMsgType type,
	const QMessageLogContext &context, const QString &msg)
{
	fputs(msg.toLocal8Bit().constData(), stderr);
}
#endif // LMMS_BUILD_WIN32


inline void loadTranslation( const QString & tname,
	const QString & dir = lmms::ConfigManager::inst()->localeDir() )
{
	auto t = new QTranslator(QCoreApplication::instance());
	QString name = tname + ".qm";

	if (t->load(name, dir))
	{
		QCoreApplication::instance()->installTranslator(t);
	}
}


//! @brief Splits a CLI arg in the form "--foo=bar" into "--foo" and "bar"
//! @param arg A command-line argument, presumably from `argv`
//! @returns Two `std::string_view`s, containing everything up to (but
//! not including) the first occurence of `=` or `:`, and everything
//! after it, respectively..
constexpr std::pair<std::string_view, std::string_view> splitarg(std::string_view arg)
{
	using std::operator""sv;
	const auto pos = arg.find_first_of(":=");
	return pos == std::string_view::npos
		? std::make_pair(arg, ""sv)
		: std::make_pair(arg.substr(0, pos), arg.substr(1 + pos));
}


//! @brief Get filename without file extension or trailing slash
//!
//! For example, `foo.tar.gz` becomes `foo.tar`, and
//! `/home/Documents/` becomes `/home/Documents`, but
//! `/home/foo.tar.gz/` becomes `/home/foo.tar.gz`.
constexpr std::string_view baseName(std::string_view path)
{
#ifdef LMMS_BUILD_WIN32
	constexpr char SEP = '\\';
#else
	constexpr char SEP = '/';
#endif
	if (path.back() == SEP)
	{
		path.remove_suffix(1);
		return path;
	}
	if (auto pos = path.find_last_of('.'); pos != std::string_view::npos)
	{
		path.remove_suffix(path.size() - pos);
	}
	return path;
}


//! @brief Exit with error message if @p path isn't a file, or is an empty file
//! @param path The file path to check
//! @param context A string to prefix the error message with
static void fileCheck(std::string_view path, const char* context = "") {
	QFileInfo f{QString::fromLocal8Bit(path.data(), path.size())};
	if (!f.size())
	{
		badusage("%s%sThe file ‘%.*s’ has no content\n", context, context ? ": " : "", static_cast<int>(path.size()), path.data());
	}
	if (f.isDir())
	{
		badusage("%s%s‘%.*s’ is a directory\n", context, context ? ": " : "", static_cast<int>(path.size()), path.data());
	}
}


//! @brief Different program modes, determined by `argv[1]` (or lack thereof)
enum class Subcommand
{
	none,     //!< `lmms …`: normal GUI mode
	bundle,   //!< `lmms bundle …`: create a project bundle
	compress, //!< `lmms compress …`: .mmp -> .mmpz
	dump,     //!< `lmms dump …`: .mmpz -> .mmp
	render,   //!< `lmms render …`: headless audio rendering
	upgrade,  //!< `lmms upgrade …`: upgrade project file
};


//! @brief Do the thing
int main(int argc, char **argv)
{
	using namespace lmms;
	using std::operator""sv;

#ifdef LMMS_BUILD_WIN32
	// Don't touch redirected streams here
	// GetStdHandle should be called before AttachConsole
	HANDLE hStdIn = GetStdHandle(STD_INPUT_HANDLE);
	HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
	HANDLE hStdErr = GetStdHandle(STD_ERROR_HANDLE);
	FILE *fIn, *fOut, *fErr;
	// Enable console output if available
	if (AttachConsole(ATTACH_PARENT_PROCESS))
	{
		if (!hStdIn) { freopen_s(&fIn, "CONIN$", "r", stdin); }
		if (!hStdOut) { freopen_s(&fOut, "CONOUT$", "w", stdout); }
		if (!hStdErr) { freopen_s(&fErr, "CONOUT$", "w", stderr); }
	}
	// Make Qt's debug message handlers work
	qInstallMessageHandler(consoleMessageHandler);
#endif

	auto subcmd = Subcommand::none;
	bool allowRoot = false;
	std::string configPath;
	std::string inputPath;
	std::string outputPath;

	// Specific to Subcommand::none
	bool maximizeWindow = true;

	// Specific to Subcommand::render
	bool renderTracks = false;
	bool renderLoop = false;
	OutputSettings os{44100, 160, OutputSettings::BitDepth::Depth16Bit, OutputSettings::StereoMode::Stereo};
	ProjectRenderer::ExportFileFormat eff = ProjectRenderer::ExportFileFormat::Wave;
	std::string profilingPath;
	
	int argi = 1;
	// Check for subcommand, if present
	if (argc > 1)
	{
		const auto a = std::string_view{argv[1]};
		if (a == "-h"sv || a == "help"sv || a == "--help"sv || a == "?"sv || a == "-?"sv || a == "/?"sv)
		{
			// TODO(rubiefawn): Update lmms.1, the CLI has many, many changes.
			// TODO(rubiefawn): Attempt to exec(man 1 lmms) when appropriate.
			// See git's show_man_page() in builtin/help.c for example.
			// For Windows, render lmms.1 to html, install that, and
			// open that; see git's show_html_page() in buildin/help.c.
			// The below puts() should be a fallback only shown in
			// cases where the first fails.
			// TODO(rubiefawn): Generate this help text at compile time? mandoc -Tutf8 doc/lmms.1
			// TODO(rubiefawn): Include manpage in Doxygen? mandoc -Thtml doc/lmms.1
			std::puts(
				"usage:\n"
				"\tlmms           Start lmms in normal GUI mode\n"
				"\tlmms bundle    Create a project bundle\n"
				"\tlmms compress  Compress .mmp -> .mmpz\n"
				"\tlmms dump      Uncompress .mmpz -> .mmp\n"
				"\tlmms help      Show help\n" // Not actually a subcommand lol
				"\tlmms render    Render project file to an audio file\n"
				"\tlmms upgrade   Render each track in a project file to audio files\n"
				"\n"
				"detailed manual: https://lmms.io/documentation\n"
			);
			return EXIT_SUCCESS;
		}
		if (a == "-v"sv || a == "--version"sv)
		{
			std::printf(
				"lmms %s\n"
				"Copyright © %s\n"
				"\n"
				"license: GNU General Public License v2.0 or later\n"
				"target: %s %s\n"
				"qt: %s\n"
				"compiler: %s\n"
				"options: %s\n",
				LMMS_VERSION,
				LMMS_PROJECT_COPYRIGHT,
				LMMS_BUILDCONF_PLATFORM, LMMS_BUILDCONF_MACHINE,
				QT_VERSION_STR,
				LMMS_BUILDCONF_COMPILER_VERSION,
				LMMS_BUILD_OPTIONS
			);
			return EXIT_SUCCESS;
		}
		if (a == "bundle"sv) { subcmd = Subcommand::bundle; }
		else if (a == "compress"sv) { subcmd = Subcommand::compress; }
		else if (a == "dump"sv) { subcmd = Subcommand::dump; }
		else if (a == "render"sv) { subcmd = Subcommand::render; }
		else if (a == "upgrade"sv) { subcmd = Subcommand::upgrade; }
		if (subcmd != Subcommand::none) { ++argi; }
	}

	switch (subcmd)
	{
	case Subcommand::none:
		for (; argi < argc; ++argi)
		{
			const auto [a, v] = splitarg(std::string_view{argv[argi]});
			if (a == "--allowroot"sv) { allowRoot = true; }
			else if (a == "-c"sv || a == "--config"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected config file path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				configPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (a == "--qwindowgeometry"sv)
			{
				if (++argi == argc) { badusage("Expected geometry in WxH+X+Y form after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				// NOTE: Qt handles the --qwindowgeometry WxH+X+Y option to
				// set the window geometry accordingly. If this is
				// provided, do not force the window to maximize as usual.
				maximizeWindow = false;
			}
			else if (!a.starts_with('-')) { inputPath = std::string{argv[argi]}; }
			else { badusage("lmms: Unknown option ‘%s’", a.data()); }
		}
		break;
	case Subcommand::bundle:
		for (; argi < argc; ++argi)
		{
			const auto [a, v] = splitarg(std::string_view{argv[argi]});
			if (a == "--allowroot"sv) { allowRoot = true; }
			else if (a == "-c"sv || a == "--config"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected config file path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				configPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (a == "-o"sv || a == "--output"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected bundle output path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				outputPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (!a.starts_with('-')) { inputPath = std::string{argv[argi]}; }
			else { badusage("lmms bundle: Unknown option ‘%s’", a.data()); }
		}
		break;
	case Subcommand::compress: [[fallthrough]];
	case Subcommand::dump:
		for (; argi < argc; ++argi)
		{
			const auto a = std::string_view{argv[argi]};
			if (a == "--allowroot"sv) { allowRoot = true; }
			else if (!a.starts_with('-')) { inputPath = std::string{argv[argi]}; }
			else { badusage("lmms %s: Unknown option ‘%s’", subcmd == Subcommand::compress ? "compress" : "dump", a.data()); }
		}
		break;
	case Subcommand::render:
		for (; argi < argc; ++argi)
		{
			const auto [a, v] = splitarg(std::string_view{argv[argi]});
			if (a == "--allowroot"sv) { allowRoot = true; }
			else if (a == "-c"sv || a == "--config"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected config file path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				configPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (a == "-t"sv || a == "--tracks"sv) { renderTracks = true; }
			else if (a == "-a"sv || a == "--float"sv) { os.setBitDepth(OutputSettings::BitDepth::Depth32Bit); }
			else if (a == "-b"sv || a == "--bitrate"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected bitrate in KBit/s after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				const auto v2 = v.empty() ? std::string_view{argv[argi]} : v;
				// v2 is an entire nil-terminated string, or the the latter half of one
				const auto b = std::strtol(v2.data(), nullptr, 10);
				// strtol() will return either 0, LONG_MIN, or LONG_MAX on failure, depending on the reason.
				// All of these are well outside the acceptable range, so no need to explicitly handle them
				if (64 > b || b > 384) { badusage("Bitrate ‘%.*s’ is malformed or not in the range [64, 384]", static_cast<int>(v2.size()), v2.data()); }
				os.setBitrate(b);
			}
			else if (a == "-f"sv || a == "--format"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected output format after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				const auto t = v.empty() ? std::string_view{argv[argi]} : v;
				if (t == "wav"sv) { eff = ProjectRenderer::ExportFileFormat::Wave; }
				else if (t == "flac"sv) { eff = ProjectRenderer::ExportFileFormat::Flac; }
#ifdef LMMS_HAVE_OGGVORBIS
				else if (t == "ogg"sv) { eff = ProjectRenderer::ExportFileFormat::Ogg; }
#endif
#ifdef LMMS_HAVE_MP3LAME
				else if (t == "mp3"sv) { eff = ProjectRenderer::ExportFileFormat::MP3; }
#endif
				else { badusage("Output format ‘%.*s’ is invalid", static_cast<int>(t.size()), t.data()); }
			}
			else if (a == "-l"sv || a == "--loop"sv) { renderLoop = true; }
			else if (a == "-m"sv || a == "--mode"sv)
			{
				// TODO: Allow mono output for non-mp3 formats
				if (v.empty() && ++argi == argc) { badusage("Expected stereo mode after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				const auto m = v.empty() ? argv[argi][0] : v[0];
				switch (m)
				{
				case 's':
					os.setStereoMode(OutputSettings::StereoMode::Stereo);
					break;
				case 'j':
					os.setStereoMode(OutputSettings::StereoMode::JointStereo);
					break;
				case 'm':
					os.setStereoMode(OutputSettings::StereoMode::Mono);
					break;
				default:
					badusage("Stereo mode ‘%c’ is invalid", m);
				}
			}
			else if (a == "-o"sv || a == "--output"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected output path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				outputPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (a == "-p"sv || a == "--profile"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected profiling output path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				profilingPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (a == "-s"sv || a == "--samplerate"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected samplerate in Hz after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				const auto v2 = v.empty() ? std::string_view{argv[argi]} : v;
				// v2 is an entire nil-terminated string, or the the latter half of one
				const auto s = std::strtol(v2.data(), nullptr, 10);
				// strtol() will return either 0, LONG_MIN, or LONG_MAX on failure, depending on the reason.
				// All of these are well outside the acceptable range, so no need to explicitly handle them
				if (44100 > s || s > 192000) { badusage("Samplerate ‘%.*s’ is malformed or not in the range [44100, 192000]", static_cast<int>(v2.size()), v2.data()); }
				os.setSampleRate(s);
			}
			else if (!a.starts_with('-')) { inputPath = std::string{argv[argi]}; }
			else { badusage("lmms render: Unknown option ‘%s’", a.data()); }
		}
		if (os.getStereoMode() == OutputSettings::StereoMode::JointStereo && eff != ProjectRenderer::ExportFileFormat::MP3)
		{
			badusage("lmms render: Joint stereo mode is invalid for output formats other than mp3");
		}
		break;
	case Subcommand::upgrade:
		for (; argi < argc; ++argi)
		{
			const auto [a, v] = splitarg(std::string_view{argv[argi]});
			if (a == "--allowroot"sv) { allowRoot = true; }
			else if (a == "-c"sv || a == "--config"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected config file path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				configPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (a == "-o"sv || a == "--output"sv)
			{
				if (v.empty() && ++argi == argc) { badusage("Expected upgrade output path after ‘%.*s’", static_cast<int>(a.size()), a.data()); }
				outputPath = v.empty() ? std::string{argv[argi]} : v;
			}
			else if (!a.starts_with('-')) { inputPath = std::string{argv[argi]}; }
			else { badusage("lmms upgrade: Unknown option ‘%s’", a.data()); }
		}
		break;
	}

#if !defined(LMMS_BUILD_WIN32) && !defined(LMMS_BUILD_HAIKU)
	if ((getuid() == 0 || geteuid() == 0) && !allowRoot)
	{
		badusage("LMMS should not be run as root. Use ‘--allowroot’ to override this.");
	}
#else
	if (allowRoot)
	{
		std::fprintf(stderr, "‘--allowroot’ has no effect on the %s platform\n", LMMS_BUILDCONF_PLATFORM);
	}
#endif

	// `lmms compress` and `lmms dump` don't need the core application
	// so just take care of those cases first and early return
	if (subcmd == Subcommand::compress || subcmd == Subcommand::dump)
	{
		fileCheck(inputPath, subcmd == Subcommand::compress ? "lmms compress" : "lmms dump");
		QFile f{QString::fromLocal8Bit(inputPath.data(), inputPath.size())};
		f.open(QIODevice::ReadOnly);
		const auto d = subcmd == Subcommand::compress
			? qCompress(f.readAll())
			: qUncompress(f.readAll());
		std::puts(d.constData());
		return EXIT_SUCCESS;
	}

#ifdef LMMS_DEBUG_FPE
	// Enable exceptions for certain floating point results
	// FE_UNDERFLOW is disabled for the time being
	feenableexcept(FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW /*| FE_UNDERFLOW*/);
	// Install the SIGFPE trap handler
	signal(SIGFPE, sigfpeHandler);
#endif
	signal(SIGINT, gui::GuiApplication::sigintHandler);

#if _POSIX_C_SOURCE >= 1 || _XOPEN_SOURCE || _POSIX_SOURCE
	struct sigaction sa;
	sa.sa_handler = SIG_IGN;
	sa.sa_flags = SA_SIGINFO;
	if (sigemptyset(&sa.sa_mask)) { fputs("Signal initialization failed", stderr); }
	if (sigaction(SIGPIPE, &sa, nullptr)) { fputs("Signal initialization failed", stderr); }
#endif

#if defined(LMMS_HAVE_SYS_PRCTL_H) && defined(PR_SET_CHILD_SUBREAPER)
	// Set the "child subreaper" attribute so that plugin child processes remain as lmms'
	// children even when some wrapper process exits, as it may happen with wine
	if (prctl(PR_SET_CHILD_SUBREAPER, 1)) { perror("prctl(PR_SET_CHILD_SUBREAPER)"); }
#endif

	NotePlayHandleManager::init();
	srand(getpid() + time(0)); // initialize RNG
	disableDenormals();
#if (QT_VERSION < QT_VERSION_CHECK(6, 0, 0))
	// High-DPI scaling is always enabled in Qt >= 6.0
	QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
#endif
	QCoreApplication* app = subcmd == Subcommand::render
		? new QCoreApplication(argc, argv)
		: new gui::MainApplication(argc, argv);

	ConfigManager::inst()->loadConfigFile(QString::fromLocal8Bit(inputPath.data(), inputPath.size()));

	// set language
	QString pos = ConfigManager::inst()->value("app", "language");
	if (pos.isEmpty()) { pos = QLocale::system().name().left(2); }

	// load actual translation for LMMS
	loadTranslation(pos);
	// load translation for Qt-widgets/-dialogs
#ifdef QT_TRANSLATIONS_DIR
	// load from the original path first
	loadTranslation(QString("qt_") + pos, QT_TRANSLATIONS_DIR);
#endif
	// override it with bundled/custom one, if exists
	loadTranslation(QString("qt_") + pos, ConfigManager::inst()->localeDir());

	if (subcmd == Subcommand::bundle)
	{
		fileCheck(inputPath, "lmms bundle");
		DataFile f{QString::fromLocal8Bit(inputPath.data(), inputPath.size())};
		const auto p = baseName(outputPath.empty()
			? inputPath + ".bundle"
			: outputPath
		);
		f.writeFile(QString::fromLocal8Bit(p.data(), p.size()), true);
		return EXIT_SUCCESS;
	}

	if (subcmd == Subcommand::upgrade)
	{
		fileCheck(inputPath, "lmms upgrade");
		DataFile f{QString::fromLocal8Bit(inputPath.data(), inputPath.size())};
		if (!outputPath.empty())
		{
			f.writeFile(QString::fromLocal8Bit(outputPath.data(), outputPath.size()));
		}
		else
		{
			QTextStream s{stdout};
			f.write(s);
			std::fflush(stdout);
		}
		return EXIT_SUCCESS;
	}

	bool destroyEngine = false;
	if (subcmd == Subcommand::render)
	{
		Engine::init(true);
		destroyEngine = true;
		fileCheck(inputPath, "lmms render");
		Engine::getSong()->loadProject(QString::fromLocal8Bit(inputPath.data(), inputPath.size()));
		if (Engine::getSong()->isEmpty())
		{
			fprintf(stderr, "lmms render: The project file ‘%s’ has no tracks\n", inputPath.data());
			return EXIT_FAILURE;
		}
		Engine::getSong()->setExportLoop(renderLoop);

		// when rendering multiple tracks, renderOut is a directory
		// otherwise, it is a file, so we need to append the file extension
		auto renderOut = QString::fromLocal8Bit(baseName(outputPath).data()); + renderTracks
			? ".tracks"
			: ProjectRenderer::getFileExtensionFromFormat(eff);

		auto r = new RenderManager(os, eff, renderOut);
		QCoreApplication::instance()->connect(r, SIGNAL(finished()), SLOT(quit()));

		// timer for progress-updates
		auto t = new QTimer{r};
		r->connect(t, SIGNAL(timeout()), SLOT(updateConsoleProgress())); // FIXME: No more SIGNAL()/SLOT() macros
		t->start(200);

		if (!profilingPath.empty())
		{
			Engine::audioEngine()->profiler().setOutputFile(QString::fromLocal8Bit(
				profilingPath.data(),
				profilingPath.size()
			));
		}

		if (renderTracks) { r->renderTracks(); } else { r->renderProject(); }
	}

	if (subcmd == Subcommand::none)
	{
		using namespace lmms::gui;
		new GuiApplication();

		// re-intialize RNG - shared libraries might have srand() or
		// srandom() calls in their init procedure
		srand( getpid() + time( 0 ) );

		if (!inputPath.empty()) { fileCheck(inputPath); }
		bool shouldImport = inputPath.ends_with(".mid")
			|| inputPath.ends_with(".midi")
			|| inputPath.ends_with(".rmi")
			|| inputPath.ends_with(".h2song");
		auto inputFile = QString::fromLocal8Bit(inputPath.data(), inputPath.size());
		// recover a file?
		QString recoveryFile = ConfigManager::inst()->recoveryFile();

		bool recoveryFilePresent = QFileInfo(recoveryFile).exists() && QFileInfo(recoveryFile).isFile();
		bool autoSaveEnabled = ConfigManager::inst()->value("ui", "enableautosave").toInt();
		if (recoveryFilePresent)
		{
			QMessageBox mb;
			mb.setWindowTitle(MainWindow::tr("Project recovery"));
			mb.setIcon(QMessageBox::Warning);
			mb.setWindowIcon(embed::getIconPixmap("icon_small"));
			mb.setWindowFlags(Qt::WindowCloseButtonHint);
			mb.setText(QString{
				"<html>"
				"<p style=\"margin-left:6\">%1</p>"
				"<table cellpadding=\"3\">"
				"  <tr>"
				"    <td><b>%2</b></td>"
				"    <td>%3</td>"
				"  </tr>"
				"  <tr>"
				"    <td><b>%4</b></td>"
				"    <td>%5</td>"
				"  </tr>"
				"</table>"
				"</html>"}.arg(
				MainWindow::tr( "There is a recovery file present. "
					"It looks like the last session did not end "
					"properly or another instance of LMMS is "
					"already running. Do you want to recover the "
					"project of this session?" ),
				MainWindow::tr( "Recover" ),
				MainWindow::tr( "Recover the file. Please don't run "
					"multiple instances of LMMS when you do this." ),
				MainWindow::tr( "Discard" ),
				MainWindow::tr( "Launch a default session and delete "
					"the restored files. This is not reversible." )
			));

			// setting all buttons to the same roles allows us
			// to have a custom layout
			auto discard = mb.addButton(MainWindow::tr("Discard"), QMessageBox::AcceptRole);
			auto recover = mb.addButton(MainWindow::tr("Recover"), QMessageBox::AcceptRole);

			// have a hidden exit button
			auto exit = mb.addButton("", QMessageBox::RejectRole);
			exit->setVisible(false);

			// set icons
			recover->setIcon( embed::getIconPixmap( "recover" ) );
			discard->setIcon( embed::getIconPixmap( "discard" ) );

			mb.setDefaultButton( recover );
			mb.setEscapeButton( exit );

			mb.exec();
			if (mb.clickedButton() == discard) { getGUI()->mainWindow()->sessionCleanup(); }
			else if( mb.clickedButton() == recover ) // Recover
			{
				inputFile = recoveryFile;
				getGUI()->mainWindow()->setSession( MainWindow::SessionState::Recover );
			}
			else { return EXIT_SUCCESS; }
		}

		// first show the Main Window and then try to load given file

		// [Settel] workaround: showMaximized() doesn't work with
		// FVWM2 unless the window is already visible -> show() first
		getGUI()->mainWindow()->show();
		if (maximizeWindow) { getGUI()->mainWindow()->showMaximized(); }

		// Handle macOS-style FileOpen QEvents, unless the user chose to recover
		QString queuedFile = static_cast<MainApplication *>( app )->queuedFile();
		if (!queuedFile.isEmpty() && inputFile != recoveryFile) { inputFile = queuedFile; }

		if (!inputFile.isEmpty() && shouldImport) { ImportFilter::import(inputFile, Engine::getSong()); }
		else if (!inputFile.isEmpty())
		{
			if (inputFile == recoveryFile) { Engine::getSong()->createNewProjectFromTemplate(inputFile); }
			else { Engine::getSong()->loadProject(inputFile); }
		}
		// If enabled, open last project if there is one. Else, create
		// a new one.
		else if(ConfigManager::inst()->value("app", "openlastproject").toInt()
			&& !ConfigManager::inst()->recentlyOpenedProjects().isEmpty() && !recoveryFilePresent)
		{
			QString f = ConfigManager::inst()-> recentlyOpenedProjects().first();
			QFileInfo recentFile{f};

			if (recentFile.exists() && recentFile.suffix().toLower() != "mpt")
			{
				Engine::getSong()->loadProject(f);
			}
			else { Engine::getSong()->createNewProject(); }
		}
		else { Engine::getSong()->createNewProject(); }

		// Finally we start the auto save timer and also trigger the
		// autosave one time as recover.mmp is a signal to possible other
		// instances of LMMS.
		if (autoSaveEnabled) { gui::getGUI()->mainWindow()->autoSaveTimerReset(); }
	}

	const int ret = app->exec();
	delete app;
	if (destroyEngine) { Engine::destroy(); }
	NotePlayHandleManager::free();

	// ProjectRenderer::updateConsoleProgress() doesn't return line after render
	if (subcmd == Subcommand::render) { puts(""); }

#ifdef LMMS_BUILD_WIN32
	// Cleanup console
	if (HWND hConsole = GetConsoleWindow(); hConsole)
	{
		SendMessage(hConsole, WM_CHAR, (WPARAM)VK_RETURN, (LPARAM)0);
		FreeConsole();
	}
#endif
	return ret;
}
