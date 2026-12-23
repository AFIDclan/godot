# agent_bridge: the agent editor (tbd fork)

The Godot editor, run windowed, driven by agents through a native **MCP server inside the editor process**, with the
game it runs reachable over the editor's own debugger connection. A superset tool: anything the editor or the game can
do, in any scene, with nothing added per scene. The user watches the agents work in the editor's **Agents** dock.

## Halves

- **Editor side** (`editor/`, editor builds only)
  - `AgentMCPServer` (`agent_mcp_server.*`): MCP over streamable HTTP (JSON-RPC 2.0, protocol 2025-11-25 / 06-18 /
    03-26 / 2024-11-05), `POST /mcp` answering `application/json`, or for a call still running after 5 s an event stream kept alive with comments
    (Claude Code drops a request unanswered for 60 s); no stream of its own (`GET` is 405), sessions by
    `Mcp-Session-Id` (an unknown id is adopted, so clients survive an editor restart), `DELETE` ends one, `GET /health`.
    Bound to **127.0.0.1** only, port **24700** (`AGENT_BRIDGE_PORT`; `0` off); not started in a headless editor
    (imports, bakes). Origin checked (local pages only). Polled on the editor's main thread each frame: editor tools run
    there, one at a time; game tools are sent to the game and answered when it replies, so calls from several agents
    are in flight together. While calls are in flight the editor loop runs at ~1 ms sleep whatever its focus.
  - `AgentDock` (`agent_dock.*`): every call (time, agent, tool, arguments, ms, result / error, colour by state), the
    agents, the game instances (agent, scene, switches, pid, state, script errors).
  - `AgentDebuggerPlugin`: the game side's messages (`agent:hello`, `agent:reply`, `agent:commands`, `agent:event`).
  - `AgentEditorPlugin`: the glue. The debugger server is kept open (`set_keep_open`) so a Play / Stop in the run bar
    doesn't cut the agents' games off.
- **Game side** (`agent_bridge.*`, every build): the `AgentBridge` singleton. In a game the agent editor started (its
  Play or `play`: the editor sets `AGENT_BRIDGE_EDITOR` in its environment, which its games inherit; Main keeps
  `--remote-debug` out of `OS.get_cmdline_args`) with the debugger attached, it registers the debugger capture `agent` and answers `agent:req [id, op, args]` with
  `agent:reply [id, result]`: screenshot (window, a given camera, one object isolated), eval (Expression or a GDScript
  snippet, coroutines awaited), node tree / find / get / set / call, a held override camera, input injection (actions,
  keys, mouse), wait, monitors (frame / GPU / CPU ms stats, render passes, video memory), record (frames to disk with
  the clock stepped 1/fps, a contact sheet), the log ring (every print and error). Outside the editor it is only a
  registry: nothing listens, nothing is loaded.
  - **A call runs at the game's next `process_frame`**, in the order the calls came, never where it arrives: with a
    debugger attached GDScript looks for messages in the middle of scripts (`line_poll`, every 2048 lines), and an eval
    run there changed the world under the function it interrupted. `process_frame` comes while the tree is paused too. At
    a debugger break or in a long load there are no frames: the call waits, is answered after, and if the editor gave
    up on it first (its timeout says so) it still runs. `hello` alone is answered on the spot (it only reads).
  - Coroutines (a snippet that awaits, an async command) come back to C++ as a `GDScriptFunctionState` that nothing
    else holds (the signal it awaits keeps a Callable, not a reference): the bridge holds it (and the snippet's
    instance) until `completed`, else it is freed before it resumes and the call never answers.
  - `isolate`: the other nodes' meshes and the screen layers hidden, and the framing camera sees render layer 20 only,
    given for the picture to the target's meshes and every light: what the fork's GPU scene draws without nodes
    (ship, city kit) is left out that way. The sky stays behind it.
- **The project's commands**: `AgentBridge.register_command(name, callable, description, {arg: what})` from one script
  the module loads into every editor-run game: project setting `agent_bridge/commands_script` (default
  `res://dev/agent_commands.gd`, a Node). The callable gets the arguments Dictionary and may await; Images in its result
  come back as pictures. The editor caches the last list seen (`.godot/agent_bridge_commands.json`) and offers each as
  an MCP tool `cmd_<name>`, so they show in `tools/list` from the next session on.

## The live world

With the project setting `agent_bridge/live_world` the project's own world runs **inside the editor**: an addon builds it
under a viewport with a 3D world of its own and calls `live_attach(viewport, scene)` (`live_detach` when it goes). It is
then one more instance, the one game tools go to for a caller with no game of its own.

- Scripts run as in a game (`core/object/script_language`, GDScript, PackedScene: placeholders only for the scenes
  opened for editing), autoloads too; `set_user_args` gives the world its switches.
- The addon takes the tool `world` (op start / stop / restart / state / seat) and, with `set_live_gate(callable)`, says
  when each agent's call may run (one camera is in the world at a time): calls wait in `live_request`, asked again
  every frame. `is_live_busy()`, `release_camera()`.
- `watch_files()` / `take_changed_files()`: the files written under the project, told by the system
  (`file_watch.*`, Windows; "*": it lost count, compare everything). `live_objects(class)`: every live object of a
  class, such as shaders made at run time.
- Textures keep their import settings: the editor's "used in 3D" detection is off in such a project.
- Shader edits compile quickly (`servers/rendering/renderer_rd`): a version's variants are compiled as they are needed,
  those used before first (`ShaderRD`); in an editor the draw waits for the specialized pipeline, not the ubershader,
  and the pipelines last drawn with start again together (`PipelineHashMapRD::note_drawn`).

## Tools

| tool | what |
|---|---|
| `agent_hello` | name yourself for the dock |
| `editor_state` | project, edited / open scenes, selection, instances, agents |
| `scene` | op list / open / save |
| `node` | op tree / find / get / set / add / remove / reparent / select on the edited scene (undoable, selection follows) |
| `editor_undo` | undo / redo |
| `editor_screenshot` | the editor window, or its 3D / 2D viewport |
| `editor_log` | the editor's output since a cursor |
| `editor_script` | GDScript in the editor (`editor`, `scene`, `undo`, `fs` in scope) |
| `fs` | op scan / reimport |
| `play` / `stop` / `instances` | game instances: the editor's binary, windowed, debugger attached, game switches after `--` |
| `game_screenshot` | the game's window / a camera / one object isolated |
| `game_eval` | an Expression or GDScript in the game |
| `game_node` | op tree / find / get / set / call in the game |
| `game_camera` | a held free camera at x,y,z,yaw,pitch (or look_at), optional picture; release |
| `game_input` | actions, keys, mouse buttons, mouse motion as real events |
| `game_wait`, `game_pause`, `game_step` | time: run frames / seconds, suspend, one frame |
| `game_monitors` | performance and video memory, over frames |
| `game_record` | a clip (frames + mp4 with ffmpeg) and a contact sheet |
| `game_log` | the game's output and errors since a cursor |
| `game_command`, `cmd_<name>` | the project's own commands |
| `world` | the live world: op start / stop / restart / state / seat |

Values (`node set`, `game_node set`): JSON numbers / bools / strings, `[x, y, z]` lists for vectors and colours, Godot
text (`Vector3(1, 2, 3)`, `Color(0.2, 0.6, 1)`), `'x,y,z'`, `res://` paths for resources, each converted to the type
of the property it replaces. Picture `save` paths: `res://` / `user://`, absolute (`C:/...` or a POSIX shell's
`/c/...`), else under `res://.scratch/`.

## Game instances

`play` launches `OS.create_instance` with what `EditorRun` passes (`--path`, `--remote-debug`, `--editor-pid`) plus
`--audio-driver Dummy` (unless `audio`), the agent's Godot `flags`, `--scene` and, after `--`, the game's `switches`
(the main scene: with the project setting `agent_bridge/main_switches` before them, a quick boot say, unless `full`);
it waits for the game's hello (its first frame). Each instance has a time cap (`max_seconds`, 1800), can be killed on a
script error in a project script (`kill_on_script_error`), and is listed with its owner; game tools default to the
caller's latest instance. A machine-wide run limit: `AGENT_BRIDGE_LOCKS` (lock files, `;`-separated) — each game claims
a free one (`agent-editor-game ... pid=<n>`; a file whose pid belongs to no process of this machine counts as free) and frees it when it ends. The
editor's debugger takes at most 4 sessions. Games the user starts with Play are listed too (agent "(the editor's
Play)") and reachable the same way.

## Building

Built in with every editor / template build (inert outside the editor). The fork's SCons option `program_suffix=<s>`
names the binary `godot.windows.editor.x86_64.<s>.exe` while sharing the plain build's objects: a second editor to
test while the first is running (Windows locks a running exe).
