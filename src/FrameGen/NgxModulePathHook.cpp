#include "NgxModulePathHook.h"

#include <intrin.h>
#include <map>

#include <delayimp.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace TheosRenderPipeline::NgxHost
{
	namespace
	{
		struct PatchedImport
		{
			void** slot{ nullptr };
			void* original{ nullptr };
            void* replacement{ nullptr };
            DWORD protection{};
			bool protectedAgain{ true };
		};

		struct ActiveHook
		{
			HMODULE featureModule{ nullptr };
			std::wstring normalLoaderPathW;
			std::string normalLoaderPathA;
			std::vector<PatchedImport> patches;
			std::size_t users{ 0 };
		};

		std::mutex g_hookMutex;
		std::map<HMODULE, ActiveHook> g_hooks;

		HMODULE CallerModule(void* address)
		{
			MEMORY_BASIC_INFORMATION info{};
			return VirtualQuery(address, &info, sizeof(info)) ? static_cast<HMODULE>(info.AllocationBase) : nullptr;
		}

		std::string ToAnsi(const std::wstring& a_text)
		{
			if (a_text.empty()) {
				return {};
			}
			const auto required = ::WideCharToMultiByte(
				CP_ACP, 0, a_text.c_str(), -1, nullptr, 0, nullptr, nullptr);
			if (required <= 1) {
				return {};
			}
			std::string result(static_cast<std::size_t>(required), '\0');
			if (::WideCharToMultiByte(
					CP_ACP, 0, a_text.c_str(), -1, result.data(), required, nullptr, nullptr) <= 0) {
				return {};
			}
			result.pop_back();
			return result;
		}

		template <class Char>
		DWORD CopyModulePath(
			const std::basic_string<Char>& a_path,
			Char* a_destination,
			DWORD a_capacity)
		{
			if (!a_destination || a_capacity == 0 || a_path.empty()) {
				return 0;
			}
			if (a_path.size() >= a_capacity) {
				const auto copied = static_cast<std::size_t>(a_capacity - 1);
				std::copy_n(a_path.data(), copied, a_destination);
				a_destination[copied] = Char{};
				::SetLastError(ERROR_INSUFFICIENT_BUFFER);
				return a_capacity;
			}
			std::copy(a_path.begin(), a_path.end(), a_destination);
			a_destination[a_path.size()] = Char{};
			return static_cast<DWORD>(a_path.size());
		}

		DWORD WINAPI HookGetModuleFileNameW(
			HMODULE a_module,
			LPWSTR a_filename,
			DWORD a_capacity)
		{
			const auto caller = CallerModule(_ReturnAddress());
			const auto originalResult = ::GetModuleFileNameW(a_module, a_filename, a_capacity);
			std::scoped_lock lock(g_hookMutex);
			const auto it = g_hooks.find(caller);
			if (it == g_hooks.end() || !a_module || !a_filename || a_capacity == 0 ||
				a_module == caller) {
				return originalResult;
			}
			return CopyModulePath(it->second.normalLoaderPathW, a_filename, a_capacity);
		}

		DWORD WINAPI HookGetModuleFileNameA(
			HMODULE a_module,
			LPSTR a_filename,
			DWORD a_capacity)
		{
			const auto caller = CallerModule(_ReturnAddress());
			const auto originalResult = ::GetModuleFileNameA(a_module, a_filename, a_capacity);
			std::scoped_lock lock(g_hookMutex);
			const auto it = g_hooks.find(caller);
			if (it == g_hooks.end() || !a_module || !a_filename || a_capacity == 0 ||
				a_module == caller) {
				return originalResult;
			}
			return CopyModulePath(it->second.normalLoaderPathA, a_filename, a_capacity);
		}

		bool ReplacePointer(void** a_slot, void* a_replacement, void** a_original, bool& a_protectedAgain, DWORD& a_protection)
		{
			if (!a_slot || !a_replacement || !a_original) {
				return false;
			}
			DWORD oldProtection = 0;
			if (!::VirtualProtect(a_slot, sizeof(*a_slot), PAGE_READWRITE, &oldProtection)) {
				return false;
			}
			a_protection = oldProtection;
			*a_original = ::InterlockedExchangePointer(a_slot, a_replacement);
			DWORD ignored = 0;
			a_protectedAgain = ::VirtualProtect(a_slot, sizeof(*a_slot), oldProtection, &ignored) != FALSE;
			return true;
		}

		bool RestorePointer(const PatchedImport& a_patch)
		{
			if (!a_patch.slot || !a_patch.original ||
                (*a_patch.slot != a_patch.replacement && *a_patch.slot != a_patch.original)) {
				return false;
			}
			DWORD oldProtection = 0;
			if (!::VirtualProtect(
					a_patch.slot, sizeof(*a_patch.slot), PAGE_READWRITE, &oldProtection)) {
				return false;
			}
			::InterlockedExchangePointer(a_patch.slot, a_patch.original);
			DWORD ignored = 0;
			return ::VirtualProtect(a_patch.slot, sizeof(*a_patch.slot), a_patch.protection, &ignored) != FALSE;
		}

		bool IsTargetImport(const char* a_name, void** a_replacement)
		{
			if (!a_name || !a_replacement) {
				return false;
			}
			if (std::strcmp(a_name, "GetModuleFileNameW") == 0) {
				*a_replacement = reinterpret_cast<void*>(&HookGetModuleFileNameW);
				return true;
			}
			if (std::strcmp(a_name, "GetModuleFileNameA") == 0) {
				*a_replacement = reinterpret_cast<void*>(&HookGetModuleFileNameA);
				return true;
			}
			return false;
		}

		bool ImageHeaders(
			HMODULE a_module,
			std::byte** a_base,
			IMAGE_NT_HEADERS64** a_ntHeaders)
		{
			if (!a_module || !a_base || !a_ntHeaders) {
				return false;
			}
			auto* base = reinterpret_cast<std::byte*>(a_module);
			auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
				return false;
			}
			auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE ||
				nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
				return false;
			}
			*a_base = base;
			*a_ntHeaders = nt;
			return true;
		}

		void PatchNamedImport(
			IMAGE_THUNK_DATA64* a_nameThunk,
			IMAGE_THUNK_DATA64* a_iatThunk,
			std::byte* a_base,
			std::vector<PatchedImport>& a_patches)
		{
			if (!a_nameThunk || !a_iatThunk || IMAGE_SNAP_BY_ORDINAL64(a_nameThunk->u1.Ordinal)) {
				return;
			}
			auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(
				a_base + a_nameThunk->u1.AddressOfData);
			void* replacement = nullptr;
			if (!IsTargetImport(reinterpret_cast<const char*>(import->Name), &replacement)) {
				return;
			}
			auto* slot = reinterpret_cast<void**>(&a_iatThunk->u1.Function);
			void* original = nullptr;
			bool protectedAgain = false; DWORD protection{};
			if (ReplacePointer(slot, replacement, &original, protectedAgain, protection)) {
				a_patches.push_back({ slot, original, replacement, protection, protectedAgain });
			}
		}

		void PatchNormalImports(
			std::byte* a_base,
			IMAGE_NT_HEADERS64* a_ntHeaders,
			std::vector<PatchedImport>& a_patches)
		{
			const auto& directory =
				a_ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (directory.VirtualAddress == 0 ||
				directory.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
				return;
			}
			auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
				a_base + directory.VirtualAddress);
			for (; descriptor->Name != 0; ++descriptor) {
				auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(
					a_base + descriptor->FirstThunk);
				auto* names = descriptor->OriginalFirstThunk == 0 ? nullptr :
					reinterpret_cast<IMAGE_THUNK_DATA64*>(
						a_base + descriptor->OriginalFirstThunk);
				if (!names) {
					continue;
				}
				for (; names->u1.AddressOfData != 0 && iat->u1.Function != 0; ++names, ++iat) {
					PatchNamedImport(names, iat, a_base, a_patches);
				}
			}
		}

		void PatchDelayImports(
			std::byte* a_base,
			IMAGE_NT_HEADERS64* a_ntHeaders,
			std::vector<PatchedImport>& a_patches)
		{
			const auto& directory =
				a_ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
			if (directory.VirtualAddress == 0 || directory.Size < sizeof(ImgDelayDescr)) {
				return;
			}
			auto* descriptor = reinterpret_cast<ImgDelayDescr*>(
				a_base + directory.VirtualAddress);
			for (; descriptor->rvaDLLName != 0; ++descriptor) {
				if ((descriptor->grAttrs & dlattrRva) == 0 ||
					descriptor->rvaIAT == 0 || descriptor->rvaINT == 0) {
					continue;
				}
				auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(
					a_base + descriptor->rvaIAT);
				auto* names = reinterpret_cast<IMAGE_THUNK_DATA64*>(
					a_base + descriptor->rvaINT);
				for (; names->u1.AddressOfData != 0; ++names, ++iat) {
					PatchNamedImport(names, iat, a_base, a_patches);
				}
			}
		}
	}

	struct ModulePathHook::State
	{
		bool installed{ false };
		HMODULE module{};
	};

	ModulePathHook::ModulePathHook() : state_(std::make_unique<State>()) {}

	ModulePathHook::~ModulePathHook()
	{
		if (state_ && state_->installed) {
			Restore();
		}
	}

	bool ModulePathHook::Install(
		HMODULE a_featureModule,
		const std::filesystem::path& a_normalLoaderPath)
	{
		if (!state_ || state_->installed || !a_featureModule || a_normalLoaderPath.empty()) {
			return false;
		}
		std::byte* base = nullptr;
		IMAGE_NT_HEADERS64* ntHeaders = nullptr;
		if (!ImageHeaders(a_featureModule, &base, &ntHeaders)) {
			return false;
		}

		std::scoped_lock lock(g_hookMutex);
		auto& active = g_hooks[a_featureModule];
		if (active.featureModule) {
			if (active.featureModule != a_featureModule ||
				active.normalLoaderPathW != a_normalLoaderPath.wstring()) {
				return false;
			}
			++active.users;
			state_->module = a_featureModule;
			state_->installed = true;
			return true;
		}
		active.featureModule = a_featureModule;
		active.normalLoaderPathW = a_normalLoaderPath.wstring();
		active.normalLoaderPathA = ToAnsi(active.normalLoaderPathW);
		active.users = 1;

		PatchNormalImports(base, ntHeaders, active.patches);
		PatchDelayImports(base, ntHeaders, active.patches);
		if (active.patches.empty()) {
			g_hooks.erase(a_featureModule);
			return false;
		}
		state_->module = a_featureModule;
		state_->installed = true;
		return std::all_of(active.patches.begin(), active.patches.end(), [](const auto& patch) { return patch.protectedAgain; });
	}

	bool ModulePathHook::Restore()
	{
		if (!state_ || !state_->installed) {
			return false;
		}
		std::scoped_lock lock(g_hookMutex);
        const auto it = g_hooks.find(state_->module);
        if (it == g_hooks.end()) { return false; }
        auto& active = it->second;
        if (active.users > 1) {
            --active.users; state_->installed = false; return true;
        }
        bool restored = true;
        for (auto patch = active.patches.rbegin(); patch != active.patches.rend(); ++patch) {
            restored = RestorePointer(*patch) && restored;
        }
        // Keep the registry and callback storage if restoration is uncertain.
        if (restored) { g_hooks.erase(it); state_->installed = false; }
        return restored;
    }
}
