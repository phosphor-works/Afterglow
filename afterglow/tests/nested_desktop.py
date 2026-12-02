# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
"""Opt-in native UI tests in a temporary KWin desktop.

HeadlessDesktop runs KWin's virtual backend, with no window on the user's
desktop. Input goes through KWin's emulated input (EIS, with libei and
libxkbcommon), and screenshots through KWin's screenshot interface. It needs
XDG_RUNTIME_DIR, and the aglow of the build next to afterglow for aglow run.
Run the caller under dbus-run-session (run_on_private_bus), so that the test
KWin, its emulated input and its screenshots are on a private session bus.
"""
import ctypes as C
import json
import os
from pathlib import Path
import re
import select
import signal
import subprocess
import sys
import time
import uuid
import zlib

# The user's KWin plugins (PlasmaZones) must not load into the test compositor.
KWINRC = ("[Plugins]\nplasmazonesEnabled=false\nkwin_effect_plasmazonesEnabled=false\n"
          "kwin_effect_plasmazones_overviewEnabled=false\n")

# Key names (keysyms) for characters that are not a keysym name as they are.
KEY_NAMES = {" ": "space", "-": "minus", "/": "slash", ".": "period", ",": "comma", "_": "underscore",
             "=": "equal", "+": "plus", ":": "colon", ";": "semicolon", "'": "apostrophe",
             '"': "quotedbl", "!": "exclam", "?": "question", "(": "parenleft", ")": "parenright",
             "[": "bracketleft", "]": "bracketright", "<": "less", ">": "greater", "|": "bar",
             "&": "ampersand", "*": "asterisk", "$": "dollar", "#": "numbersign", "@": "at",
             "%": "percent", "^": "asciicircum", "~": "asciitilde", "{": "braceleft", "}": "braceright"}


def check(condition, *detail):
    """Raises AssertionError when condition is false. Not assert: python -O must
    not turn the checks off, or skip the X calls that some checks make."""
    if not condition:
        raise AssertionError(*detail)


def run_on_private_bus(argv, timeout):
    """Runs ARGV under dbus-run-session, so that the nested KWin does not join the user's session bus, and returns
    its exit status. The run has a process group of its own. At the time limit or an interrupt, SIGTERM goes to the
    whole group, so that the harness stops KWin and Afterglow and removes what it made (exit_on_sigterm). SIGKILL
    follows for what is left 15 s later."""
    process = subprocess.Popen(["dbus-run-session", "--", *map(str, argv)], start_new_session=True)
    try:
        return process.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        print(f"Timed out after {timeout} s", file=sys.stderr)
        code = 124
    except KeyboardInterrupt:
        code = 128 + signal.SIGINT
    stop_group(process, 15)
    return code


def stop_group(process, grace):
    """Stops PROCESS and every process in its group, which start_new_session made. SIGTERM goes to the whole group,
    and SIGKILL to what is left GRACE seconds later. The group lives on after its leader ends: dbus-run-session exits
    at SIGTERM and leaves the program it ran, such as a KWin, to systemd. So this waits for the group to be empty, not
    for the leader."""
    deadline = time.monotonic() + grace
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(process.pid, sig)
        except ProcessLookupError:
            break
        while time.monotonic() < deadline:
            # A zombie is still in its group: reap the leader, or the group never empties.
            process.poll()
            try:
                os.killpg(process.pid, 0)
            except ProcessLookupError:
                break
            time.sleep(0.1)
        deadline = time.monotonic() + 5
    process.wait()


def exit_on_sigterm():
    """Makes SIGTERM end the harness by SystemExit, so that its finally blocks and with statements stop KWin and
    Afterglow and remove the temporary files. Python's default for SIGTERM ends the process at once. The process
    that run_on_private_bus starts calls this first."""
    signal.signal(signal.SIGTERM, lambda signum, frame: sys.exit(128 + signum))


# A package for harnesses that read the scene and shader state of a pane. `aglow run --pane N inspect read`
# saves both in the package's state file and returns after the write.
INSPECT_PACKAGE = {"id": "inspect", "version": "1.0.0", "api_version": 1, "state_version": 1, "entry": "main",
                   "modules": {"main": "init.luau"},
                   "commands": {"read": {"summary": "Save the scene and shader state of the pane"}}}
INSPECT_MODULE = '''
local revision=0
local function fail(ev,err) return {afterglow.output_error(ev,err.message.."\\n"),afterglow.exit(ev,1)} end
return {
 on_load=function(ev) revision=ev.storage.revision end,
 run_command=function(_,ev)
  local result,err=afterglow.await(afterglow.scene_state(ev.pane))
  if not result then return fail(ev,err) end
  local active,problem=afterglow.await(afterglow.shaders(ev.pane))
  if not active then return fail(ev,problem) end
  result.shaders=active.shaders
  local saved,failure=afterglow.await(afterglow.state_write(result,revision))
  if not saved then return fail(ev,failure) end
  revision=saved.revision
 end,
}
'''


def install_inspector(config):
    """Installs the inspect package in the Afterglow configuration directory CONFIG. Returns a function of a run
    function and a pane that reads the pane's state: a dict with "scene" and "shaders"."""
    package = Path(config) / "scripts/inspect"
    package.mkdir(parents=True)
    (package / "package.json").write_text(json.dumps(INSPECT_PACKAGE))
    (package / "init.luau").write_text(INSPECT_MODULE)
    state = Path(config) / "state/scripts/inspect.json"
    # A read applies three effects, and a script applies at most 20 in any second (ScriptHost::MaxEffectsPerSecond):
    # back-to-back reads would get their state_write dropped. Five reads that start in one second, and all three
    # effects of the read before them, make 18.
    reads = []

    def inspect(run, pane):
        if len(reads) == 5:
            time.sleep(max(0.0, reads.pop(0) + 1.0 - time.monotonic()))
        reads.append(time.monotonic())
        run("--pane", pane, "inspect", "read")
        return json.loads(state.read_text())["value"]
    return inspect


def wait_for(condition, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = condition()
        if result:
            return result
        time.sleep(0.05)
    raise AssertionError(f"Timed out waiting for {condition}")


def desktop_environment(root, socket):
    """The environment of the applications of a test desktop whose KWin listens on SOCKET, with ROOT as their
    configuration directory. It also writes ROOT/kwinrc and the private download directory."""
    # The application environment. A private data home keeps the user's own
    # scripts and shader packs out of the run, and private cache and state
    # homes keep the run's caches and state out of the user's. The runtime
    # directory stays the user's: KWin makes its socket there, and so does
    # Afterglow, under the name of the nested display, which no other
    # Afterglow uses. The audio server is found there too. The generic
    # platform theme and the Basic style keep portal activation and the
    # desktop style out of the run. Qt's default message pattern keeps log
    # lines in the form that the harnesses match, whatever the developer's
    # own pattern is.
    env = dict(os.environ, XDG_CONFIG_HOME=str(root), XDG_DATA_HOME=str(root / "data"),
               XDG_CACHE_HOME=str(root / "cache"), XDG_STATE_HOME=str(root / "state"),
               QT_QPA_PLATFORM="wayland", WAYLAND_DISPLAY=socket,
               QT_QPA_PLATFORMTHEME="generic", QT_QUICK_CONTROLS_STYLE="Basic",
               QT_MESSAGE_PATTERN="%{if-category}%{category}: %{endif}%{message}")
    # A harness started in an Afterglow pane inherits that pane's control
    # socket and pane ID. `afterglow ctl` and `aglow run` would then call the
    # user's instance instead of the nested one, and default to a pane that
    # the nested one does not have. Without them they find the socket of the
    # nested display. An Afterglow from before restoreEnvironment() also
    # handed its panes its shell integration, which the tests' own startup
    # sets when it was not given.
    for name in ("AFTERGLOW_SOCKET", "AFTERGLOW_PANE_ID", "QT_WAYLAND_SHELL_INTEGRATION"):
        env.pop(name, None)
    (root / "kwinrc").write_text(KWINRC)
    # A Save dialog of a download opens in the download directory: a
    # private one, so that a test that saves never writes to the user's.
    (root / "downloads").mkdir(exist_ok=True)
    (root / "user-dirs.dirs").write_text(f'XDG_DOWNLOAD_DIR="{root / "downloads"}"\n')
    return env


class EmulatedInput:
    """Keyboard and pointer input through KWin's emulated input (EIS): org.kde.KWin.EIS.RemoteDesktop on the
    session bus of the KWin gives the socket, and libei sends the events, as a device does. Call it only on the
    private bus of a test KWin: on the user's bus, the input goes to the user's desktop."""

    EVENT_SEAT_ADDED, EVENT_DEVICE_RESUMED = 3, 8
    CAP_POINTER_ABSOLUTE, CAP_KEYBOARD, CAP_BUTTON = 1 << 1, 1 << 2, 1 << 5
    BUTTON_LEFT = 0x110

    def __init__(self, keyboard=True, pointer=False, name=b'afterglow-tests'):
        import dbus
        bus = dbus.SessionBus()
        # KWin makes its Wayland socket before it takes its name on the bus.
        wait_for(lambda: bus.name_has_owner('org.kde.KWin'))
        remote = bus.get_object('org.kde.KWin', '/org/kde/KWin/EIS/RemoteDesktop')
        # KWin's capabilities: 1 keyboard, 2 pointer, 4 touch.
        fd, self.cookie = remote.connectToEIS(dbus.Int32((1 if keyboard else 0) | (2 if pointer else 0)),
                                              dbus_interface='org.kde.KWin.EIS.RemoteDesktop')
        self.lib = lib = C.CDLL('libei.so.1')
        for function, restype in (('ei_new_sender', C.c_void_p), ('ei_get_event', C.c_void_p),
                                  ('ei_event_get_seat', C.c_void_p), ('ei_event_get_device', C.c_void_p),
                                  ('ei_device_ref', C.c_void_p), ('ei_now', C.c_uint64),
                                  ('ei_event_get_type', C.c_int), ('ei_get_fd', C.c_int),
                                  ('ei_setup_backend_fd', C.c_int), ('ei_device_has_capability', C.c_bool)):
            getattr(lib, function).restype = restype
        lib.ei_new_sender.argtypes = [C.c_void_p]
        for function in ('ei_get_event', 'ei_get_fd', 'ei_now', 'ei_dispatch', 'ei_event_get_type',
                         'ei_event_get_seat', 'ei_event_get_device', 'ei_event_unref', 'ei_device_ref'):
            getattr(lib, function).argtypes = [C.c_void_p]
        lib.ei_setup_backend_fd.argtypes = [C.c_void_p, C.c_int]
        lib.ei_configure_name.argtypes = [C.c_void_p, C.c_char_p]
        lib.ei_device_has_capability.argtypes = [C.c_void_p, C.c_int]
        lib.ei_device_start_emulating.argtypes = [C.c_void_p, C.c_uint32]
        lib.ei_device_keyboard_key.argtypes = [C.c_void_p, C.c_uint32, C.c_bool]
        lib.ei_device_pointer_motion_absolute.argtypes = [C.c_void_p, C.c_double, C.c_double]
        lib.ei_device_button_button.argtypes = [C.c_void_p, C.c_uint32, C.c_bool]
        lib.ei_device_frame.argtypes = [C.c_void_p, C.c_uint64]
        self.ei = lib.ei_new_sender(None)
        lib.ei_configure_name(self.ei, name)
        if lib.ei_setup_backend_fd(self.ei, fd.take()) != 0:
            raise RuntimeError('libei did not take the EIS socket')
        wanted = (self.CAP_KEYBOARD if keyboard else 0) | (self.CAP_POINTER_ABSOLUTE | self.CAP_BUTTON if pointer else 0)
        # ei_seat_bind_capabilities() takes each capability as an argument of its own, then NULL.
        bound = [C.c_int(1 << bit) for bit in range(8) if wanted & (1 << bit)]
        self.keyboard = self.pointer = None
        sequence = [1]
        deadline = time.monotonic() + 10
        while (keyboard and self.keyboard is None) or (pointer and self.pointer is None):
            if time.monotonic() > deadline:
                raise TimeoutError('KWin gave no emulated keyboard or pointer')
            select.select([lib.ei_get_fd(self.ei)], [], [], .1)
            lib.ei_dispatch(self.ei)
            while event := lib.ei_get_event(self.ei):
                kind = lib.ei_event_get_type(event)
                if kind == self.EVENT_SEAT_ADDED:
                    lib.ei_seat_bind_capabilities(C.c_void_p(lib.ei_event_get_seat(event)), *bound, C.c_void_p(None))
                elif kind == self.EVENT_DEVICE_RESUMED:
                    device = lib.ei_event_get_device(event)
                    for role, capability in (('keyboard', self.CAP_KEYBOARD), ('pointer', self.CAP_POINTER_ABSOLUTE)):
                        if getattr(self, role) is None and wanted & capability \
                                and lib.ei_device_has_capability(device, capability):
                            setattr(self, role, lib.ei_device_ref(device))
                            lib.ei_device_start_emulating(getattr(self, role), sequence[0])
                            sequence[0] += 1
                lib.ei_event_unref(event)

    def frame(self, device):
        self.lib.ei_device_frame(device, self.lib.ei_now(self.ei))

    def close(self):
        """Ends the connection: KWin removes the devices, and a seat with no pointer left sends no pointer events."""
        if self.ei:
            self.lib.ei_unref.argtypes = [C.c_void_p]
            self.lib.ei_unref(self.ei)
            self.ei = None

    def flush(self):
        self.lib.ei_dispatch(self.ei)

    def key(self, code, press, flush=True):
        """Presses or releases the key of evdev code CODE."""
        self.lib.ei_device_keyboard_key(self.keyboard, code, press)
        self.frame(self.keyboard)
        if flush:
            self.flush()

    def move(self, x, y):
        """Moves the pointer to X, Y in the logical coordinates of the outputs."""
        self.lib.ei_device_pointer_motion_absolute(self.pointer, float(x), float(y))
        self.frame(self.pointer)
        self.flush()

    def button(self, press, code=BUTTON_LEFT):
        self.lib.ei_device_button_button(self.pointer, code, press)
        self.frame(self.pointer)
        self.flush()

    def drain(self):
        """Reads what KWin sent, so that its socket does not fill."""
        while select.select([self.lib.ei_get_fd(self.ei)], [], [], 0)[0]:
            self.lib.ei_dispatch(self.ei)
            while event := self.lib.ei_get_event(self.ei):
                self.lib.ei_event_unref(event)


class Keymap:
    """The evdev key code and the shift level of a keysym name, in the keymap that HeadlessDesktop gives KWin."""

    LAYOUT = 'us'

    class _Names(C.Structure):
        _fields_ = [(field, C.c_char_p) for field in ('rules', 'model', 'layout', 'variant', 'options')]

    def __init__(self):
        lib = C.CDLL('libxkbcommon.so.0')
        lib.xkb_context_new.restype = C.c_void_p
        lib.xkb_context_new.argtypes = [C.c_int]
        lib.xkb_keymap_new_from_names.restype = C.c_void_p
        lib.xkb_keymap_new_from_names.argtypes = [C.c_void_p, C.POINTER(self._Names), C.c_int]
        lib.xkb_keymap_min_keycode.argtypes = lib.xkb_keymap_max_keycode.argtypes = [C.c_void_p]
        lib.xkb_keymap_min_keycode.restype = lib.xkb_keymap_max_keycode.restype = C.c_uint32
        lib.xkb_keymap_key_get_syms_by_level.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32, C.c_uint32,
                                                         C.POINTER(C.POINTER(C.c_uint32))]
        lib.xkb_keysym_from_name.restype = C.c_uint32
        lib.xkb_keysym_from_name.argtypes = [C.c_char_p, C.c_int]
        lib.xkb_keymap_unref.argtypes = lib.xkb_context_unref.argtypes = [C.c_void_p]
        self.lib = lib
        context = lib.xkb_context_new(0)
        names = self._Names(b'evdev', b'pc105', self.LAYOUT.encode(), b'', b'')
        keymap = lib.xkb_keymap_new_from_names(context, C.byref(names), 0)
        check(keymap, 'libxkbcommon made no keymap')
        self.codes = {}
        for level in (1, 0):
            for code in range(lib.xkb_keymap_min_keycode(keymap), lib.xkb_keymap_max_keycode(keymap) + 1):
                syms = C.POINTER(C.c_uint32)()
                for index in range(lib.xkb_keymap_key_get_syms_by_level(keymap, code, 0, level, C.byref(syms))):
                    # The lowest key code and level win: the main key of a keysym, not a keypad key.
                    self.codes.setdefault((syms[index], level), code - 8)
        lib.xkb_keymap_unref(keymap)
        lib.xkb_context_unref(context)

    def lookup(self, name):
        """(evdev code, True when the keysym needs Shift) of the keysym NAME, such as Return, a or Shift_L."""
        sym = self.lib.xkb_keysym_from_name(name.encode(), 0)
        check(sym, f'No keysym {name}')
        for level in (0, 1):
            if (sym, level) in self.codes:
                return self.codes[(sym, level)], level == 1
        raise AssertionError(f'No key for {name} in the {self.LAYOUT} layout')


KEY_SHIFT_LEFT = 42


class PrivateAudio:
    """An audio server of a test's own: PipeWire, WirePlumber with no hardware and pipewire-pulse, with their
    sockets, configuration and state under ROOT. env() gives a client this server. No stream, sink or module reaches
    the user's audio server, and no sound reaches a device. Run the caller under dbus-run-session
    (run_on_private_bus): the servers then use the private session bus too."""

    # The policy of WirePlumber, which links the streams, with no device monitors and no saved state.
    WIREPLUMBER = """wireplumber.profiles = {
  afterglow-test = {
    inherits = [ policy, mixin.systemwide-session, mixin.stateless ]
  }
}
"""

    def __init__(self, root):
        self.root = root
        self.runtime = root / "run"
        self.native = self.runtime / "pulse" / "native"
        self.processes = []
        self.log = None

    def env(self, env):
        """ENV with this server for libpulse and PipeWire clients."""
        return dict(env, PULSE_SERVER=f"unix:{self.native}", PIPEWIRE_RUNTIME_DIR=str(self.runtime))

    def __enter__(self):
        try:
            self.runtime.mkdir(mode=0o700, parents=True)
            config = self.root / "config"
            (config / "wireplumber" / "wireplumber.conf.d").mkdir(parents=True)
            (config / "wireplumber" / "wireplumber.conf.d" / "afterglow-test.conf").write_text(self.WIREPLUMBER)
            server_env = dict(os.environ, XDG_RUNTIME_DIR=str(self.runtime), PIPEWIRE_RUNTIME_DIR=str(self.runtime),
                              XDG_CONFIG_HOME=str(config), XDG_STATE_HOME=str(self.root / "state"))
            # No X display (PipeWire's X11 bell) and no other server's address.
            for name in ("DISPLAY", "XAUTHORITY", "PULSE_SERVER", "PIPEWIRE_REMOTE"):
                server_env.pop(name, None)
            self.log = (self.root / "audio.log").open("w")

            def start(argv):
                self.processes.append(subprocess.Popen(argv, env=server_env, stdout=self.log,
                                                       stderr=subprocess.STDOUT, start_new_session=True))

            start(["pipewire"])
            wait_for(lambda: self._alive() and (self.runtime / "pipewire-0").exists())
            start(["wireplumber", "--profile", "afterglow-test"])
            start(["pipewire-pulse"])
            wait_for(lambda: self._alive() and subprocess.run(
                ["pactl", "info"], env=self.env(os.environ), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                timeout=5).returncode == 0)
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def _alive(self):
        for process in self.processes:
            if process.poll() is not None:
                raise RuntimeError(f"{process.args[0]} exited with status {process.returncode}: see "
                                   f"{self.root / 'audio.log'}")
        return True

    def __exit__(self, *_):
        for process in reversed(self.processes):
            stop_group(process, 5)
        self.processes.clear()
        if self.log:
            self.log.close()
            self.log = None


class HeadlessDesktop:
    """A KWin with no window on the user's desktop: the virtual backend on a socket of its own, with one output of
    WIDTH x HEIGHT logical pixels. Input goes through KWin's emulated input (EmulatedInput). Run the caller under
    dbus-run-session, so that KWin, its emulated input and its screenshot interface are on a private session bus."""

    def __init__(self, root, width=1100, height=750, fixed_size=False):
        if not 640 <= width <= 7680 or not 480 <= height <= 4320:
            raise ValueError("Invalid headless desktop dimensions")
        if not os.path.isabs(os.environ.get("XDG_RUNTIME_DIR", "")):
            raise RuntimeError("XDG_RUNTIME_DIR is not an absolute path: KWin makes its socket there")
        self.width, self.height = width, height
        self.root = root
        self.socket = f"afterglow-headless-{os.getpid()}"
        self.env = desktop_environment(root, self.socket)
        # No X display: a client that falls back to X11 must fail, not open a window on the user's desktop.
        for name in ("DISPLAY", "XAUTHORITY"):
            self.env.pop(name, None)
        self.log = (root / "kwin.log").open("w")
        self.process = None
        self.keyboard = None
        self.mouse = None
        self.keymap = None

    def __enter__(self):
        try:
            # KWin builds its keymap from these: the same one as Keymap.
            kwin_env = dict(self.env, QT_QPA_PLATFORM="offscreen", WAYLAND_DISPLAY="", XKB_DEFAULT_RULES="evdev",
                            XKB_DEFAULT_MODEL="pc105", XKB_DEFAULT_LAYOUT=Keymap.LAYOUT, XKB_DEFAULT_VARIANT="",
                            XKB_DEFAULT_OPTIONS="")
            self.process = subprocess.Popen(
                ["kwin_wayland", "--virtual", "--socket", self.socket, "--width", str(self.width),
                 "--height", str(self.height), "--no-lockscreen", "--no-global-shortcuts", "--no-kactivities"],
                env=kwin_env, stdout=self.log, stderr=subprocess.STDOUT)
            wait_for(self._socket_ready)
            return self
        except BaseException:
            self._print_log()
            self.__exit__(None, None, None)
            raise

    def _print_log(self):
        try:
            self.log.flush()
            tail = (self.root / "kwin.log").read_text(errors="replace")[-3000:]
            print(f"kwin_wayland log:\n{tail}", file=sys.stderr)
        except OSError:
            pass

    def _socket_ready(self):
        if self.process.poll() is not None:
            raise RuntimeError(f"kwin_wayland exited with status {self.process.returncode}")
        return (Path(os.environ["XDG_RUNTIME_DIR"]) / self.socket).exists()

    def _input(self):
        # Made at the first use: a run that sends no input asks KWin for no device.
        if self.keyboard is None:
            self.keymap = Keymap()
            self.keyboard = EmulatedInput(keyboard=True)
        return self.keyboard

    def size(self):
        return self.width, self.height

    def pointer(self, kind, px, py, held=False):
        """A motion (6), press (4) or release (5) of button 1 at PX, PY. HELD is not used: KWin keeps the state of the
        button itself. The pointer exists only until the release: a pointer that stays
        would send its position to each window that opens under it later, as the hover of a test."""
        if self.mouse is None:
            self.mouse = EmulatedInput(keyboard=False, pointer=True)
        self.mouse.move(px, py)
        if kind in (4, 5):
            self.mouse.button(kind == 4)
        if kind == 5:
            self.mouse.close()
            self.mouse = None

    def activate(self):
        """Clicks the middle of the output, which focuses the window there."""
        self.pointer(6, self.width // 2, self.height // 2)
        self.pointer(4, self.width // 2, self.height // 2)
        self.pointer(5, self.width // 2, self.height // 2)
        time.sleep(0.3)

    def key(self, name, modifiers=()):
        """Presses a key, named as a keysym, with modifier keys held."""
        device = self._input()
        modifier_codes = [self.keymap.lookup(modifier)[0] for modifier in modifiers]
        code, _ = self.keymap.lookup(name)
        for each in modifier_codes:
            device.key(each, True)
        device.key(code, True)
        device.key(code, False)
        for each in reversed(modifier_codes):
            device.key(each, False)
        time.sleep(0.06)

    def keys(self, events):
        """Sends key events, each a pair of a keysym name and True for a press, with one flush: KWin reads them
        together and sends them to its client in one batch, as a fast typist's keys can come."""
        device = self._input()
        for name, down in events:
            device.key(self.keymap.lookup(name)[0], down, flush=False)
        device.flush()

    def text(self, value):
        """Types ASCII text. Shift is held for capitals and shifted symbols."""
        device = self._input()
        for char in value:
            code, shift = self.keymap.lookup(KEY_NAMES.get(char, char))
            if shift:
                device.key(KEY_SHIFT_LEFT, True)
            device.key(code, True)
            device.key(code, False)
            if shift:
                device.key(KEY_SHIFT_LEFT, False)
            time.sleep(0.06)

    def screenshot(self, path):
        """Saves the whole output as a PNG at PATH, through KWin's screenshot interface (ScreenShot2) on the private
        bus. Returns whether it was saved: no test reads it, so a failure is a warning."""
        import dbus
        read_end, write_end = os.pipe()
        try:
            try:
                bus = dbus.SessionBus()
                # KWin makes its Wayland socket before it takes its name on the bus.
                wait_for(lambda: bus.name_has_owner("org.kde.KWin"))
                shot = bus.get_object("org.kde.KWin", "/org/kde/KWin/ScreenShot2")
                meta = shot.CaptureWorkspace({"native-resolution": True}, dbus.types.UnixFd(write_end),
                                             dbus_interface="org.kde.KWin.ScreenShot2", timeout=10)
            finally:
                os.close(write_end)
            chunks = []
            while chunk := os.read(read_end, 1 << 20):
                chunks.append(chunk)
        except dbus.DBusException as error:
            print(f"screenshot {path.name} not saved: {error.get_dbus_message()}", file=sys.stderr)
            return False
        finally:
            os.close(read_end)
        data = b"".join(chunks)
        width, height, stride = int(meta["width"]), int(meta["height"]), int(meta["stride"])
        # The QImage format: RGB32 (4), ARGB32 (5) and ARGB32_Premultiplied (6) are B, G, R, A bytes on a
        # little-endian host, RGBX8888 (16), RGBA8888 (17) and RGBA8888_Premultiplied (18) are R, G, B, A. The
        # desktop is opaque, so a premultiplied pixel is the same, and the X of 4 and 16 becomes an opaque alpha.
        image_format = int(meta.get("format", 6))
        if image_format not in (4, 5, 6, 16, 17, 18) or len(data) < stride * height:
            print(f"screenshot {path.name} not saved: format {image_format}, {len(data)} bytes", file=sys.stderr)
            return False
        rows = []
        for y in range(height):
            row = bytearray(data[y * stride:y * stride + width * 4])
            if image_format in (4, 5, 6):
                row[0::4], row[2::4] = row[2::4], row[0::4]
            if image_format in (4, 16):
                row[3::4] = b"\xff" * width
            rows.append(b"\0" + bytes(row))

        def chunk(kind, payload):
            body = kind + payload
            return len(payload).to_bytes(4, "big") + body + zlib.crc32(body).to_bytes(4, "big")

        header = width.to_bytes(4, "big") + height.to_bytes(4, "big") + bytes([8, 6, 0, 0, 0])
        Path(path).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                               + chunk(b"IDAT", zlib.compress(b"".join(rows), 6)) + chunk(b"IEND", b""))
        return True

    def __exit__(self, *_):
        for device in (self.keyboard, self.mouse):
            if device:
                device.close()
        self.keyboard = self.mouse = None
        if self.process:
            self.process.terminate()
            try:
                self.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.log.close()


class CtlError(subprocess.CalledProcessError):
    """A failed afterglow ctl, whose message has the error text of the command."""

    def __str__(self):
        return f"{super().__str__()} {self.stderr.strip()}"


class Session:
    """One Afterglow application in a nested desktop, driven through `afterglow ctl` and `aglow run`."""

    def __init__(self, binary, env, log_path):
        self.binary, self.env, self.log_path = binary, env, log_path
        # The aglow of the same build, as `afterglow run` finds it.
        self.aglow = str(Path(binary).resolve().parent / "aglow")
        self.log = log_path.open("w")
        self.app = None
        self.exit_code = None

    def start(self, title):
        self.app = subprocess.Popen([self.binary, "--title", title], env=self.env,
                                    stdout=self.log, stderr=subprocess.STDOUT)

    def stop(self):
        """Ends Afterglow with SIGTERM, as a session end does. After its clean
        shutdown Afterglow ends with the signal, so exit_code is -SIGTERM; it
        is -SIGKILL when the shutdown hung and the kill ended it."""
        if self.app and self.app.poll() is None:
            self.app.terminate()
            try:
                self.app.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.app.kill()
                self.app.wait()
        if self.app:
            self.exit_code = self.app.returncode

    def control_socket(self):
        """The control socket of the main Afterglow on the nested display, as
        InstanceSocket::sharedPath names it. The harness display name has only
        characters that the name keeps."""
        return Path(self.env["XDG_RUNTIME_DIR"]) / f"afterglow-{self.env['WAYLAND_DISPLAY']}.sock"

    def launch(self, *args, env=None):
        """Starts Afterglow again, as a desktop launcher does, and returns its
        exit code. A launch that hands its window over exits at once."""
        return subprocess.run([self.binary, *map(str, args)], env=env or self.env, stdout=self.log,
                              stderr=subprocess.STDOUT, timeout=20).returncode

    def close(self):
        self.stop()
        self.log.close()

    def log_text(self, size=3000):
        self.log.flush()
        return self.log_path.read_text(errors="replace")[-size:]

    def ctl(self, *args, timeout=5):
        result = subprocess.run([self.binary, "ctl", *map(str, args)], env=self.env, capture_output=True, text=True,
                                timeout=timeout)
        if result.returncode != 0:
            raise CtlError(result.returncode, result.args, result.stdout, result.stderr)
        return result.stdout.strip()

    def failing_ctl(self, *args):
        """Runs a ctl command that must fail, and returns its error text."""
        result = subprocess.run([self.binary, "ctl", *map(str, args)], env=self.env,
                                capture_output=True, text=True, timeout=5)
        check(result.returncode != 0, f"ctl {args} succeeded: {result.stdout}")
        return result.stderr

    def run(self, *args, check_status=True, timeout=20):
        """Runs `aglow run ARGS`, a script command, and returns its result.
        Its stdin is empty, so a command never waits for input."""
        if not os.access(self.aglow, os.X_OK):
            raise RuntimeError(f"No aglow next to {self.binary}: build with AFTERGLOW_BUILD_AGLOW=ON (the default)")
        result = subprocess.run([self.aglow, "run", *map(str, args)], env=self.env, input="",
                                capture_output=True, text=True, timeout=timeout)
        if check_status:
            check(result.returncode == 0, f"run {args} exited {result.returncode}: {result.stderr}")
        return result

    def panes(self):
        return json.loads(self.ctl("ls", "--json"))

    def screen(self, pane):
        return self.ctl("get-text", "--pane", pane, "--screen")

    def script(self, script_id):
        """The ctl diagnostics entry of one script, or None when it is not loaded."""
        return next((s for s in json.loads(self.ctl("scripts")) if s["id"] == script_id), None)

    def wait(self, condition, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                result = condition()
                if result:
                    return result
            except (subprocess.CalledProcessError, subprocess.TimeoutExpired, json.JSONDecodeError):
                pass
            if self.app.poll() is not None:
                raise AssertionError("Afterglow exited:\n" + self.log_text())
            time.sleep(0.05)
        raise AssertionError("Timeout:\n" + self.log_text(2000))

    def identity(self, pane):
        """The shell PID of a pane, from a fresh probe so that old output cannot answer."""
        nonce = uuid.uuid4().hex[:12]
        self.ctl("send-text", "--pane", pane, f"printf 'PID_{nonce}_%s_END\\n' $$\\n")
        return self.wait(lambda: re.findall(rf"PID_{nonce}_(\d+)_END", self.screen(pane)))[-1]
