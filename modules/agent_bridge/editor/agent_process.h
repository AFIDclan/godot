/**************************************************************************/
/*  agent_process.h                                                       */
/**************************************************************************/

#pragma once

#include <cstdint>

// Is any process of this machine with this (Windows) pid alive, whoever started it? OS::is_process_running answers only for
// processes this one started: asked about a lock slot's holder, it called every direct run and Blender dead (2026-12-23).
bool agent_process_alive(int64_t p_pid);
