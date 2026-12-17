#include <Windows.h>
extern "C" __declspec(dllexport) DWORD ReadCallerPath(HMODULE module,wchar_t* buffer,DWORD capacity)
{
    const auto result=GetModuleFileNameW(module,buffer,capacity);
    // Keep the return address in this module rather than tail-calling the IAT.
    SetLastError(GetLastError());
    return result;
}
