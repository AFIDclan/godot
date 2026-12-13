#include "file_watch.h"

#include "core/config/project_settings.h"

#ifdef WINDOWS_ENABLED
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

void FileWatch::_run(void *p_self) {
	FileWatch *self = static_cast<FileWatch *>(p_self);
	// (a DWORD array: the records must be aligned; 64 KB is the most a network drive takes)
	Vector<uint32_t> buffer;
	buffer.resize(16384);
	while (!self->quit.is_set()) {
		DWORD got = 0;
		if (!ReadDirectoryChangesW((HANDLE)self->handle, buffer.ptrw(), buffer.size() * 4, TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE, &got, nullptr, nullptr)) {
			break;
		}
		MutexLock lock(self->mutex);
		if (got == 0) {
			self->changed.insert("*");
			continue;
		}
		const uint8_t *at = (const uint8_t *)buffer.ptr();
		while (true) {
			const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)at;
			if (info->Action != FILE_ACTION_REMOVED && info->Action != FILE_ACTION_RENAMED_OLD_NAME) {
				self->changed.insert(String::utf16((const char16_t *)info->FileName, info->FileNameLength / 2).replace_char('\\', '/'));
			}
			if (info->NextEntryOffset == 0) {
				break;
			}
			at += info->NextEntryOffset;
		}
	}
}

bool FileWatch::start(const String &p_dir) {
	stop();
	root = p_dir;
	HANDLE h = CreateFileW((LPCWSTR)root.utf16().get_data(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		return false;
	}
	handle = h;
	quit.clear();
	thread.start(&FileWatch::_run, this);
	return true;
}

void FileWatch::stop() {
	if (!thread.is_started()) {
		return;
	}
	quit.set();
	// (the read may be about to begin as it is cancelled: closing what it reads ends it either way)
	CancelIoEx((HANDLE)handle, nullptr);
	CloseHandle((HANDLE)handle);
	thread.wait_to_finish();
	handle = nullptr;
}

#else

void FileWatch::_run(void *p_self) {}
bool FileWatch::start(const String &p_dir) { return false; }
void FileWatch::stop() {}

#endif

PackedStringArray FileWatch::take() {
	PackedStringArray out;
	if (!thread.is_started()) {
		out.push_back("*");
		return out;
	}
	MutexLock lock(mutex);
	for (const String &c : changed) {
		out.push_back(c);
	}
	changed.clear();
	return out;
}
