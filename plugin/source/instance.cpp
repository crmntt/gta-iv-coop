// Lets two copies of GTA IV run on one PC for co-op testing.
// The game refuses to start twice because of a named mutex. When the environment variable
// GTAIVCOOP_INSTANCE is set (e.g. "2"), every mutex name the game creates gets "_inst<N>" appended,
// so the copies don't see each other. All names are logged to GTAIVCoop_mutex[_N].log.
// Runs from a static constructor, i.e. while the .asi is being loaded, before the game's WinMain.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>

namespace coop
{
	std::string g_instanceTag; // "" for the normal copy, "2" etc. for extra copies (used for log/ini names)

	namespace
	{
		using CreateMutexA_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR);
		CreateMutexA_t g_origCreateMutexA = nullptr;
		FILE* g_mlog = nullptr;

		HANDLE WINAPI HookCreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL owner, LPCSTR name)
		{
			std::string n = name ? name : "";
			if (name && !g_instanceTag.empty()) n += "_inst" + g_instanceTag;
			HANDLE h = g_origCreateMutexA(sa, owner, name ? n.c_str() : nullptr);
			DWORD err = GetLastError();
			if (g_mlog && name)
			{
				std::fprintf(g_mlog, "CreateMutexA(\"%s\") -> %p%s\n", name ? n.c_str() : "<null>", h, err == ERROR_ALREADY_EXISTS ? "  ALREADY_EXISTS" : "");
				std::fflush(g_mlog);
			}
			SetLastError(err);
			return h;
		}

		// replace one imported function in the game exe's import table
		bool PatchIAT(HMODULE mod, const char* dll, const char* func, void* hook, void** orig)
		{
			auto base = (BYTE*)mod;
			auto dos = (IMAGE_DOS_HEADER*)base;
			auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
			auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!dir.VirtualAddress) return false;
			for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++)
			{
				if (_stricmp((const char*)(base + imp->Name), dll) != 0) continue;
				auto thunk = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
				auto nameThunk = (IMAGE_THUNK_DATA*)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
				for (; thunk->u1.Function; thunk++, nameThunk++)
				{
					if (IMAGE_SNAP_BY_ORDINAL(nameThunk->u1.Ordinal)) continue;
					auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + nameThunk->u1.AddressOfData);
					if (std::strcmp((const char*)ibn->Name, func) != 0) continue;
					DWORD old;
					VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
					*orig = (void*)thunk->u1.Function;
					thunk->u1.Function = (ULONG_PTR)hook;
					VirtualProtect(&thunk->u1.Function, sizeof(void*), old, &old);
					return true;
				}
			}
			return false;
		}

		struct InstanceInit
		{
			InstanceInit()
			{
				char tag[16]{};
				if (GetEnvironmentVariableA("GTAIVCOOP_INSTANCE", tag, sizeof(tag)) && std::strcmp(tag, "1") != 0) g_instanceTag = tag;
				std::string logName = g_instanceTag.empty() ? "GTAIVCoop_mutex.log" : "GTAIVCoop_mutex_" + g_instanceTag + ".log";
				std::string iniName = g_instanceTag.empty() ? ".\\GTAIVCoop.ini" : ".\\GTAIVCoop_" + g_instanceTag + ".ini";
				if (GetPrivateProfileIntA("coop", "log", 1, iniName.c_str()) != 0) g_mlog = std::fopen(logName.c_str(), "w"); // log=0: no logs
				bool ok = PatchIAT(GetModuleHandleA(nullptr), "kernel32.dll", "CreateMutexA", (void*)&HookCreateMutexA, (void**)&g_origCreateMutexA);
				if (!ok) g_origCreateMutexA = &CreateMutexA;
				if (g_mlog) { std::fprintf(g_mlog, "instance tag '%s', CreateMutexA hook %s\n", g_instanceTag.c_str(), ok ? "installed" : "NOT FOUND"); std::fflush(g_mlog); }
			}
		} g_instanceInit;
	}
}
