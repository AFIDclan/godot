#pragma once

#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/string/ustring.h"
#include "core/templates/hash_set.h"
#include "core/variant/variant.h"

// The files changed under a folder, told by the system as they are written (no scanning). Windows; elsewhere, and when
// more changed at once than the system keeps count of, "*": look for yourself.
class FileWatch {
	String root; // (absolute, '/' at its end)
	Thread thread;
	Mutex mutex;
	HashSet<String> changed;
	void *handle = nullptr;
	SafeFlag quit;

	static void _run(void *p_self);

public:
	bool start(const String &p_dir);
	void stop();
	bool is_running() const { return thread.is_started(); }
	// Since the last call: paths under the folder.
	PackedStringArray take();

	~FileWatch() { stop(); }
};
