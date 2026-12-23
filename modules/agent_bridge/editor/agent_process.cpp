/**************************************************************************/
/*  agent_process.cpp                                                     */
/**************************************************************************/

#include "agent_process.h"

#include "core/os/os.h"

#ifdef WINDOWS_ENABLED
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

bool agent_process_alive(int64_t p_pid) {
#ifdef WINDOWS_ENABLED
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)p_pid);
	if (!h) {
		return GetLastError() != ERROR_INVALID_PARAMETER; // (that one: no such pid; access denied and the rest: someone's there)
	}
	DWORD code = 0;
	bool alive = !GetExitCodeProcess(h, &code) || code == STILL_ACTIVE;
	CloseHandle(h);
	return alive;
#else
	return OS::get_singleton()->is_process_running(p_pid);
#endif
}
