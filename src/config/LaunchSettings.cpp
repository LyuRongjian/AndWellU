#include "LaunchSettings.h"

#include "util/helpers/helpers.h"
#include "Cafe/Account/Account.h"

#include "Cafe/OS/libs/coreinit/coreinit.h"


#include "config/ActiveSettings.h"
#include "config/NetworkSettings.h"
#include "util/crypto/aes128.h"

#include "Cafe/Filesystem/FST/FST.h"
#include "Cafe/TitleList/TitleId.h"
#include "util/helpers/StringHelpers.h"
#include <map>
#include <algorithm>
#include <cwctype>
#include <string_view>

void requireConsole();

std::optional<int> LaunchSettings::HandleCommandline(const wchar_t* lpCmdLine)
{
	// Simple whitespace-based split replacing boost::program_options::split_winmain
	std::vector<std::wstring> args;
	std::wstring_view rest(lpCmdLine ? lpCmdLine : L"");
	while (!rest.empty())
	{
		size_t start = rest.find_first_not_of(L" \t");
		if (start == std::wstring_view::npos)
			break;
		size_t end = rest.find_first_of(L" \t", start);
		if (end == std::wstring_view::npos)
			end = rest.size();
		args.emplace_back(rest.substr(start, end - start));
		rest = rest.substr(end);
	}
	return HandleCommandline(args);
}

std::optional<int> LaunchSettings::HandleCommandline(int argc, wchar_t* argv[])
{
	std::vector<std::wstring> args;
	args.reserve(argc);
	for(int i = 0; i < argc; ++i)
	{
		args.emplace_back(argv[i]);
	}
	
	return HandleCommandline(args);
}

std::optional<int> LaunchSettings::HandleCommandline(int argc, char* argv[])
{
	std::vector<std::wstring> args;
	args.reserve(argc);
	for(int i = 0; i < argc; ++i)
	{
		args.emplace_back(utf::widen(argv[i]));
	}
	
	return HandleCommandline(args);
}

namespace
{
	// Hand-rolled parser replacing boost::program_options.
	std::wstring ToLower(std::wstring_view s)
		{
			std::wstring result;
			result.reserve(s.size());
			for (wchar_t c : s)
				result.push_back(static_cast<wchar_t>(towlower(c)));
			return result;
		}

		std::map<std::wstring, std::vector<std::wstring>> ParseArgs(const std::vector<std::wstring>& args)
		{
			static constexpr std::wstring_view kValueOptions[] = {
				L"game", L"extract", L"output", L"mlc", L"title-id", L"account",
				L"cos-argstr", L"cos-mounts", L"ppcrec-lower-addr", L"ppcrec-upper-addr", L"path"
			};

			std::map<std::wstring, std::vector<std::wstring>> result;
			for (size_t i = 0; i < args.size(); ++i)
			{
				std::wstring_view arg = args[i];
				if (arg.empty() || arg[0] != L'-')
					continue; // unregistered/positional tokens are ignored
				std::wstring name = ToLower(arg.substr(arg.find_first_not_of(L'-')));
				if (name.empty())
					continue;
				std::wstring value;
				size_t eq = name.find(L'=');
				if (eq != std::wstring::npos)
				{
					value = name.substr(eq + 1);
					name = name.substr(0, eq);
				}
				else if (i + 1 < args.size() && !args[i + 1].empty() && args[i + 1][0] != L'-')
				{
					if (std::find(std::begin(kValueOptions), std::end(kValueOptions), name) != std::end(kValueOptions))
						value = args[++i];
				}
				result[name].push_back(value);
			}
			return result;
		}

		bool HasOption(const std::map<std::wstring, std::vector<std::wstring>>& vm, std::wstring_view name)
		{
			return vm.count(std::wstring(name)) > 0;
		}

		bool GetFlag(const std::map<std::wstring, std::vector<std::wstring>>& vm, std::wstring_view name)
		{
			auto it = vm.find(std::wstring(name));
			if (it == vm.end() || it->second.empty())
				return false;
			const std::wstring& value = it->second.back();
			if (value.empty())
				return true; // implicit value
			return !(value == L"0" || value == L"false" || value == L"off" || value == L"no");
		}

		std::wstring GetSingle(const std::map<std::wstring, std::vector<std::wstring>>& vm, std::wstring_view name)
		{
			auto it = vm.find(std::wstring(name));
			if (it == vm.end() || it->second.empty())
				return {};
			return it->second.back();
		}
}

std::optional<int> LaunchSettings::HandleCommandline(const std::vector<std::wstring>& args)
{
	const std::map<std::wstring, std::vector<std::wstring>> options = ParseArgs(args);

	if (HasOption(options, L"help") || HasOption(options, L"h"))
	{
		requireConsole();
		std::cout << "Usage: cemu [options]" << std::endl;
		std::cout << "  --game/-g <path>          Path of game to launch" << std::endl;
		std::cout << "  --title-id/-t <id>        Title ID of the title to be launched (overridden by --game)" << std::endl;
		std::cout << "  --mlc/-m <path>           Custom mlc folder location" << std::endl;
		std::cout << "  --account/-a <id>         Persistent id of account" << std::endl;
		std::cout << "  --cos-mounts <list>       Host:guest mounts, e.g. /tmp:/vol/temporary/" << std::endl;
		std::cout << "  --cos-argstr <args>       Custom argstr for the first RPX" << std::endl;
		std::cout << "  --extract/-e <path>       Path to WUD or WUX file for extraction" << std::endl;
		std::cout << "  --path/-p <path>          File to extract (for example meta/meta.xml)" << std::endl;
		std::cout << "  --output/-o <path>        Output path for extracted file" << std::endl;
		std::cout << "  --version/-v              Displays the version" << std::endl;
		std::cout << "  --verbose                 Log to stdout" << std::endl;
		std::cout << "  --forward-console-logging Forward OSReport etc. to stdout/stderr" << std::endl;
		std::cout << "  --force-interpreter       Force interpreter CPU emulation" << std::endl;
		std::cout << "  --enable-gdbstub          Enable GDB stub" << std::endl;
		return 0; // exit in main
	}
	if (HasOption(options, L"version") || HasOption(options, L"v"))
	{
		requireConsole();
		std::string versionStr;
#if EMULATOR_VERSION_PATCH == 0
		versionStr = fmt::format("{}.{}{}", EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_SUFFIX);
#else
		versionStr = fmt::format("{}.{}-{}{}", EMULATOR_VERSION_MAJOR, EMULATOR_VERSION_MINOR, EMULATOR_VERSION_PATCH, EMULATOR_VERSION_SUFFIX);
#endif
		std::cout << versionStr << std::endl;
		return 0; // exit in main
	}

	if (HasOption(options, L"verbose"))
		s_verbose = true;

	if (HasOption(options, L"game") || HasOption(options, L"g"))
		s_load_game_file = GetSingle(options, HasOption(options, L"game") ? L"game" : L"g");

	if (HasOption(options, L"title-id") || HasOption(options, L"t"))
	{
		auto titleParam = utf::narrow(GetSingle(options, HasOption(options, L"title-id") ? L"title-id" : L"t"));
		try
		{
			TitleId titleId{};
			if (!TitleIdParser::ParseFromStr(titleParam, titleId))
				std::cerr << "Invalid title id format";
			s_load_title_id = titleId;
		}
		catch (std::invalid_argument const& e)
		{
			std::cerr << "Expected title_param ID as an unsigned 64-bit hexadecimal string\n";
		}
	}

	if (HasOption(options, L"mlc") || HasOption(options, L"m"))
		s_mlc_path = GetSingle(options, HasOption(options, L"mlc") ? L"mlc" : L"m");

	if (HasOption(options, L"account") || HasOption(options, L"a"))
	{
		const auto id = ConvertString<uint32>(utf::narrow(GetSingle(options, HasOption(options, L"account") ? L"account" : L"a")), 16);
		if (id >= Account::kMinPersistendId)
			s_persistent_id = id;
	}

	if (GetFlag(options, L"fullscreen") || GetFlag(options, L"f"))
		s_fullscreen = true;
	if (GetFlag(options, L"ud") || GetFlag(options, L"u"))
		s_render_upside_down = true;

	if (GetFlag(options, L"nsight"))
		s_nsight_mode = true;

	if (GetFlag(options, L"force-interpreter"))
		s_force_interpreter = true;

	if (GetFlag(options, L"force-multicore-interpreter"))
		s_force_multicore_interpreter = true;

	if (GetFlag(options, L"enable-gdbstub"))
		s_enable_gdbstub = true;

	if (GetFlag(options, L"open-debugger"))
		s_open_debugger = true;

	if (HasOption(options, L"forward-console-logging"))
	{
		requireConsole();
		s_forward_console_logging = true;
	}

	if (HasOption(options, L"cos-argstr"))
	{
		std::string potential_argstr = utf::narrow(GetSingle(options, L"cos-argstr"));

		// Validate our first argument has a '.rpx'; this is a requirement of COS.
		size_t space_pos = potential_argstr.find(' ');
		std::string_view first_arg = (space_pos == std::string_view::npos) ? std::string_view(potential_argstr) : std::string_view(potential_argstr).substr(0, space_pos);
		if (first_arg.length() < 4 || first_arg.substr(first_arg.length() - 4) != ".rpx")
		{
			std::cout << "--cos-argstr's first argument _must_ be a filename that ends in '.rpx'." << std::endl;
			return 1;
		}
		s_cos_argstr = potential_argstr;
	}

	if (HasOption(options, L"cos-mounts"))
	{
		const auto it = options.find(L"cos-mounts");
		for (const auto& argument : it->second)
		{
			sint32 winDriveColonOffset = 0;
#if BOOST_OS_WINDOWS
			// on Windows a path may start with \\?\C:\ or C:\ (where C can be an arbitrary drive letter), but the delimiter is also a colon, so filter out the drive colon
			static const std::wregex winDrivePrefixRegex(LR"(^(?:\\\\\?\\)?[A-Za-z]:)");
			std::wsmatch winDrivePrefixMatch;
			if (std::regex_search(argument, winDrivePrefixMatch, winDrivePrefixRegex))
				winDriveColonOffset = static_cast<sint32>(winDrivePrefixMatch.length());
#endif
			size_t colonLocation = argument.find(L':', winDriveColonOffset);
			if (colonLocation == std::wstring::npos)
			{
				std::cerr << "Argument for a mount expects to be in the format: `path on host:path in emulated system`, was not: `" << utf::narrow(argument) << "`\n";
				continue;
			}

			s_cos_mounts[argument.substr(0, colonLocation)] = argument.substr(colonLocation + 1);
		}
	}

	std::wstring extract_path, log_path;
	std::string output_path;
	if (HasOption(options, L"extract") || HasOption(options, L"e"))
		extract_path = GetSingle(options, HasOption(options, L"extract") ? L"extract" : L"e");
	if (HasOption(options, L"path") || HasOption(options, L"p"))
		output_path = utf::narrow(GetSingle(options, HasOption(options, L"path") ? L"path" : L"p"));
	if (HasOption(options, L"output") || HasOption(options, L"o"))
		log_path = GetSingle(options, HasOption(options, L"output") ? L"output" : L"o");

	// recompiler range limit for debugging
	if (HasOption(options, L"ppcrec-lower-addr"))
	{
		uint32 addr = (uint32)StringHelpers::ToInt64(utf::narrow(GetSingle(options, L"ppcrec-lower-addr")));
		ppcRec_limitLowerAddr = addr;
	}
	if (HasOption(options, L"ppcrec-upper-addr"))
	{
		uint32 addr = (uint32)StringHelpers::ToInt64(utf::narrow(GetSingle(options, L"ppcrec-upper-addr")));
		ppcRec_limitUpperAddr = addr;
	}
	if (ppcRec_limitLowerAddr != 0 && ppcRec_limitUpperAddr != 0)
		cemuLog_log(LogType::Force, "PPCRec range limited to 0x{:08x}-0x{:08x}", ppcRec_limitLowerAddr, ppcRec_limitUpperAddr);

	if (!extract_path.empty())
	{
		ExtractorTool(extract_path, output_path, log_path);
		return 0;
	}

	return std::nullopt;
}
bool LaunchSettings::ExtractorTool(std::wstring_view wud_path, std::string_view output_path, std::wstring_view log_path)
{
	// extracting requires path of file
	if (output_path.empty())
	{
		requireConsole();
		puts("Cannot extract files because no source path was specified (-p)\n");
		return false;
	}
	// mount wud
	AES128_init();
	FSTVolume* srcVolume = FSTVolume::OpenFromDiscImage(fs::path(wud_path));
	if (!srcVolume)
	{
		requireConsole();
		puts(fmt::format("Unable to open \"%s\"\n", fs::path(wud_path).generic_string()).c_str());
		return false;
	}
	bool fileFound = false;
	std::vector<uint8> fileData = srcVolume->ExtractFile(output_path, &fileFound);
	delete srcVolume;
	if (!fileFound)
	{
		requireConsole();
		puts(fmt::format("Unable to read file \"%s\"\n", output_path).c_str());
		return false;
	}
	// output on console (if no output path was specified)
	if (!log_path.empty())
	{
		try
		{
			fs::path filename(std::wstring{ log_path });

			filename /= utf::widen(std::string(output_path));
			
			fs::path p = filename;
			p.remove_filename();
			
			fs::create_directories(p);
			std::ofstream file(filename, std::ios::out | std::ios::binary);
			file.write((const char*)fileData.data(), fileData.size());
			file.flush();
			file.close();
		}
		catch (const std::exception& ex)
		{
			cemuLog_log(LogType::Force, "can't write file: {}", ex.what());
			puts(fmt::format("can't write file: %s\n", ex.what()).c_str());
		}
	}
	else
	{
		// output to console
		requireConsole();
		printf("%.*s", (int)fileData.size(), fileData.data());
		fflush(stdout);
	}
	
	return true;
}
