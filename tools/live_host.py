#!/usr/bin/env python3
"""
live_host.py - play a WAV file in a loop through an effect plugin and turn its knobs live.

Windows only. Needs nothing but Python 3 (tkinter + ctypes, both built in): no extra .exe,
no pip packages. Audio goes out through the Windows default playback device (winmm).

    python tools/live_host.py "plugins/Glitch Drive/build/native/glitch-drive.dll" mein-loop.wav
    python tools/live_host.py "plugins/Crusher/build/native/crusher.dll"     (starts with a 120 Hz sine)
    python tools/live_host.py            (asks for the plugin with a file dialog)

Options: --bpm 90  --block 512  --buffers 4

Sources: four built-in test sines (60 / 120 / 440 / 1000 Hz) or a WAV file; a Pause button
silences the source while the effect tail keeps ringing. By default only the 3 + 3 Knob FX
parameters from plugin.json are shown and program 0 is loaded, which is exactly what the
MPC Sample gives you; untick "Nur MPC-Sample-Regler" to see every parameter. "MPC läuft" simulates a playing sequencer (tempo-synced effects lock to
the grid); otherwise only the tempo is sent.

This is a test tool for the native build (build/native/*.dll). It is not a DAW: no plugin GUI,
no MIDI, one plugin at a time.
"""
import argparse
import array
import ctypes
import ctypes.wintypes as wt
import json
import os
import struct
import sys
import threading
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

# ---------------------------------------------------------------------------
# VST2 ABI (mirrors framework/mpc_vst2_abi.h)
# ---------------------------------------------------------------------------
IntPtr = ctypes.c_ssize_t


class AEffect(ctypes.Structure):
    pass


AudioMaster = ctypes.CFUNCTYPE(IntPtr, ctypes.POINTER(AEffect), ctypes.c_int32, ctypes.c_int32,
                               IntPtr, ctypes.c_void_p, ctypes.c_float)
Dispatcher = ctypes.CFUNCTYPE(IntPtr, ctypes.POINTER(AEffect), ctypes.c_int32, ctypes.c_int32,
                              IntPtr, ctypes.c_void_p, ctypes.c_float)
FloatPP = ctypes.POINTER(ctypes.POINTER(ctypes.c_float))
Process = ctypes.CFUNCTYPE(None, ctypes.POINTER(AEffect), FloatPP, FloatPP, ctypes.c_int32)
SetParam = ctypes.CFUNCTYPE(None, ctypes.POINTER(AEffect), ctypes.c_int32, ctypes.c_float)
GetParam = ctypes.CFUNCTYPE(ctypes.c_float, ctypes.POINTER(AEffect), ctypes.c_int32)

AEffect._fields_ = [
    ("magic", ctypes.c_int32), ("dispatcher", Dispatcher), ("process", ctypes.c_void_p),
    ("setParameter", SetParam), ("getParameter", GetParam),
    ("numPrograms", ctypes.c_int32), ("numParams", ctypes.c_int32),
    ("numInputs", ctypes.c_int32), ("numOutputs", ctypes.c_int32), ("flags", ctypes.c_int32),
    ("resvd1", IntPtr), ("resvd2", IntPtr), ("initialDelay", ctypes.c_int32),
    ("realQualities", ctypes.c_int32), ("offQualities", ctypes.c_int32), ("ioRatio", ctypes.c_float),
    ("object", ctypes.c_void_p), ("user", ctypes.c_void_p),
    ("uniqueID", ctypes.c_int32), ("version", ctypes.c_int32),
    ("processReplacing", Process), ("processDoubleReplacing", ctypes.c_void_p),
    ("future", ctypes.c_char * 56),
]


class VstTimeInfo(ctypes.Structure):
    _fields_ = [(n, ctypes.c_double) for n in ("samplePos", "sampleRate", "nanoSeconds", "ppqPos", "tempo",
                                                "barStartPos", "cycleStartPos", "cycleEndPos")] + \
               [(n, ctypes.c_int32) for n in ("timeSigNumerator", "timeSigDenominator", "smpteOffset",
                                              "smpteFrameRate", "samplesToNextClock", "flags")]


class VstParameterProperties(ctypes.Structure):
    _fields_ = [("stepFloat", ctypes.c_float), ("smallStepFloat", ctypes.c_float),
                ("largeStepFloat", ctypes.c_float), ("label", ctypes.c_char * 64), ("flags", ctypes.c_int32),
                ("minInteger", ctypes.c_int32), ("maxInteger", ctypes.c_int32), ("stepInteger", ctypes.c_int32),
                ("largeStepInteger", ctypes.c_int32), ("shortLabel", ctypes.c_char * 8),
                ("displayIndex", ctypes.c_int16), ("category", ctypes.c_int16),
                ("numParametersInCategory", ctypes.c_int16), ("reserved", ctypes.c_int16),
                ("categoryLabel", ctypes.c_char * 24), ("future", ctypes.c_char * 16)]


effOpen, effClose, effSetProgram, effGetProgram = 0, 1, 2, 3
effGetParamLabel, effGetParamDisplay, effGetParamName = 6, 7, 8
effSetSampleRate, effSetBlockSize, effMainsChanged = 10, 11, 12
effGetProgramNameIndexed, effGetParameterProperties = 29, 56
effGetEffectName, effGetVendorString = 45, 47
effStartProcess, effStopProcess = 71, 72
kVstTransportPlaying, kVstPpqPosValid, kVstTempoValid = 1 << 1, 1 << 9, 1 << 10
kVstBarsValid, kVstTimeSigValid = 1 << 11, 1 << 13
kVstParameterIsSwitch, kVstParameterUsesIntegerMinMax = 1 << 0, 1 << 1


class Plugin:
    """Loads a VST2 plugin DLL and drives it the way a host does."""

    def __init__(self, path, sample_rate, block):
        self.path = path
        self.sr = float(sample_rate)
        self.block = block
        self.time = VstTimeInfo()
        self.time.timeSigNumerator, self.time.timeSigDenominator = 4, 4
        self._cb = AudioMaster(self._audio_master)          # keep a reference: ctypes would free it
        self.dll = ctypes.CDLL(os.path.abspath(path))
        main = self.dll.VSTPluginMain
        main.restype = ctypes.POINTER(AEffect)
        main.argtypes = [AudioMaster]
        p = main(self._cb)
        if not p or p.contents.magic != 0x56737450:
            raise RuntimeError("VSTPluginMain lieferte kein gültiges Plugin")
        self.ptr = p
        self.fx = p.contents
        self.dispatch(effOpen)
        self.name = self._string(effGetEffectName, size=64) or os.path.basename(path)
        self.vendor = self._string(effGetVendorString, size=64)
        self.start(self.sr)

    def _audio_master(self, effect, opcode, index, value, ptr, opt):
        if opcode == 1:            # audioMasterVersion
            return 2400
        if opcode == 7:            # audioMasterGetTime
            return ctypes.addressof(self.time)
        if opcode == 16:           # audioMasterGetSampleRate
            return int(self.sr)
        if opcode == 17:           # audioMasterGetBlockSize
            return self.block
        return 0

    def dispatch(self, opcode, index=0, value=0, ptr=None, opt=0.0):
        return self.fx.dispatcher(self.ptr, opcode, index, value, ptr, opt)

    def _string(self, opcode, index=0, size=256):
        buf = ctypes.create_string_buffer(size)
        self.dispatch(opcode, index, 0, ctypes.cast(buf, ctypes.c_void_p))
        return buf.value.decode("utf-8", "replace")

    def start(self, sample_rate):
        self.sr = float(sample_rate)
        self.time.sampleRate = self.sr
        self.dispatch(effSetSampleRate, opt=self.sr)
        self.dispatch(effSetBlockSize, value=self.block)
        self.dispatch(effMainsChanged, value=1)
        self.dispatch(effStartProcess)

    def stop(self):
        self.dispatch(effStopProcess)
        self.dispatch(effMainsChanged, value=0)

    def close(self):
        self.stop()
        self.dispatch(effClose)

    # parameters / programs
    def param_name(self, i):
        return self._string(effGetParamName, i, 64)

    def param_text(self, i):
        text, unit = self._string(effGetParamDisplay, i, 64), self._string(effGetParamLabel, i, 64)
        return f"{text} {unit}".strip()

    def param_steps(self, i):
        """Number of steps for switches/choices/ints, 0 for continuous parameters."""
        pp = VstParameterProperties()
        if self.dispatch(effGetParameterProperties, i, 0, ctypes.cast(ctypes.byref(pp), ctypes.c_void_p)):
            if pp.flags & kVstParameterIsSwitch:
                return 1
            if pp.flags & kVstParameterUsesIntegerMinMax:
                return max(0, pp.maxInteger - pp.minInteger)
        return 0

    def get(self, i):
        return self.fx.getParameter(self.ptr, i)

    def set(self, i, v):
        self.fx.setParameter(self.ptr, i, v)

    def program_names(self):
        return [self._string(effGetProgramNameIndexed, i, 64) for i in range(self.fx.numPrograms)]

    def set_program(self, i):
        self.dispatch(effSetProgram, value=i)


# ---------------------------------------------------------------------------
# WAV reading (PCM 8/16/24/32 bit, float 32/64 bit, mono or stereo) without numpy
# ---------------------------------------------------------------------------
def read_wav(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("keine WAV-Datei (RIFF/WAVE fehlt)")
    pos, fmt, pcm = 12, None, None
    while pos + 8 <= len(data):
        cid, size = data[pos:pos + 4], struct.unpack_from("<I", data, pos + 4)[0]
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = body
        elif cid == b"data":
            pcm = body
        pos += 8 + size + (size & 1)
    if fmt is None or pcm is None:
        raise ValueError("fmt- oder data-Block fehlt")
    tag, ch, sr, _, align, bits = struct.unpack_from("<HHIIHH", fmt)
    if tag == 0xFFFE and len(fmt) >= 26:            # WAVE_FORMAT_EXTENSIBLE: real tag in the sub-format GUID
        tag = struct.unpack_from("<H", fmt, 24)[0]
    n = len(pcm) // align * align
    pcm = pcm[:n]
    if tag == 3 and bits == 32:
        s = array.array("f"); s.frombytes(pcm)
    elif tag == 3 and bits == 64:
        d = array.array("d"); d.frombytes(pcm); s = array.array("f", d)
    elif tag == 1 and bits == 16:
        i = array.array("h"); i.frombytes(pcm); s = array.array("f", (x * (1 / 32768) for x in i))
    elif tag == 1 and bits == 24:
        b = bytearray(len(pcm) // 3 * 4)               # widen to 32 bit: low byte stays 0
        b[1::4], b[2::4], b[3::4] = pcm[0::3], pcm[1::3], pcm[2::3]
        i = array.array("i"); i.frombytes(b); s = array.array("f", (x * (1 / 2147483648) for x in i))
    elif tag == 1 and bits == 32:
        i = array.array("i"); i.frombytes(pcm); s = array.array("f", (x * (1 / 2147483648) for x in i))
    elif tag == 1 and bits == 8:
        s = array.array("f", ((x - 128) * (1 / 128) for x in pcm))
    else:
        raise ValueError(f"WAV-Format nicht unterstützt (Tag {tag}, {bits} Bit)")
    if sys.byteorder != "little" and tag == 1 and bits in (16, 32):
        raise ValueError("Big-Endian-System nicht unterstützt")
    left = s[0::ch]
    right = s[1::ch] if ch > 1 else array.array("f", left)
    if len(left) == 0:
        raise ValueError("WAV-Datei ist leer")
    return sr, left, right


SINES = (60, 120, 440, 1000)          # Hz; built-in test tones


def make_sine(sr, freq, amp=0.5):
    """About one second of a sine at -6 dBFS with a whole number of cycles, so it loops click-free."""
    import math
    cycles = max(1, round(freq))
    n = int(round(cycles * sr / freq))
    w = 2 * math.pi * cycles / n
    left = array.array("f", (amp * math.sin(w * i) for i in range(n)))
    return left, array.array("f", left)


# ---------------------------------------------------------------------------
# Audio output through winmm waveOut (32-bit float, stereo), refilled by a thread
# ---------------------------------------------------------------------------
winmm = ctypes.WinDLL("winmm")
kernel32 = ctypes.WinDLL("kernel32")


class WAVEFORMATEX(ctypes.Structure):
    _fields_ = [("wFormatTag", wt.WORD), ("nChannels", wt.WORD), ("nSamplesPerSec", wt.DWORD),
                ("nAvgBytesPerSec", wt.DWORD), ("nBlockAlign", wt.WORD), ("wBitsPerSample", wt.WORD),
                ("cbSize", wt.WORD)]


class WAVEHDR(ctypes.Structure):
    pass


WAVEHDR._fields_ = [("lpData", ctypes.c_void_p), ("dwBufferLength", wt.DWORD), ("dwBytesRecorded", wt.DWORD),
                    ("dwUser", ctypes.c_size_t), ("dwFlags", wt.DWORD), ("dwLoops", wt.DWORD),
                    ("lpNext", ctypes.POINTER(WAVEHDR)), ("reserved", ctypes.c_size_t)]

winmm.waveOutOpen.argtypes = [ctypes.POINTER(ctypes.c_void_p), wt.UINT, ctypes.POINTER(WAVEFORMATEX),
                              ctypes.c_size_t, ctypes.c_size_t, wt.DWORD]
for fn in ("waveOutPrepareHeader", "waveOutUnprepareHeader", "waveOutWrite"):
    getattr(winmm, fn).argtypes = [ctypes.c_void_p, ctypes.POINTER(WAVEHDR), wt.UINT]
winmm.waveOutReset.argtypes = [ctypes.c_void_p]
winmm.waveOutClose.argtypes = [ctypes.c_void_p]
kernel32.CreateEventW.restype = wt.HANDLE
kernel32.CreateEventW.argtypes = [ctypes.c_void_p, wt.BOOL, wt.BOOL, ctypes.c_wchar_p]
kernel32.WaitForSingleObject.argtypes = [wt.HANDLE, wt.DWORD]
kernel32.CloseHandle.argtypes = [wt.HANDLE]
WAVE_MAPPER, CALLBACK_EVENT, WHDR_DONE = 0xFFFFFFFF, 0x00050000, 0x00000001


class Engine:
    """Loops the WAV through the plugin and streams the result to the sound card."""

    def __init__(self, plugin, block, buffers):
        self.plugin = plugin
        self.block = block
        self.nbuf = buffers
        self.bpm = 120.0
        self.playing_transport = False
        self.bypass = False
        self.paused = False
        self.src = None                          # (left, right) loop; swapped as one tuple, thread-safe
        self.sr = 44100
        self.pos = 0
        self.thread = None
        self.running = False
        self.error = None
        self.blocks_done = 0
        # buffers the plugin reads and writes (array.array so slicing is fast)
        self.inL, self.inR = array.array("f", bytes(4 * block)), array.array("f", bytes(4 * block))
        self.outL, self.outR = array.array("f", bytes(4 * block)), array.array("f", bytes(4 * block))
        self.inter = array.array("f", bytes(8 * block))
        self.silence = array.array("f", bytes(4 * block))
        F = ctypes.POINTER(ctypes.c_float)
        addr = lambda a: ctypes.cast(a.buffer_info()[0], F)
        self.inputs = (F * 2)(addr(self.inL), addr(self.inR))
        self.outputs = (F * 2)(addr(self.outL), addr(self.outR))

    def set_audio(self, sr, left, right):
        self.sr = sr
        self.src = (left, right)

    # one block: WAV loop -> plugin -> interleaved float
    def render(self):
        n = self.block
        left, right = self.src
        total = len(left)
        p = self.pos % total
        if self.paused:                          # source silent, effect keeps running (tails ring out)
            self.inL[:] = self.silence
            self.inR[:] = self.silence
        elif p + n <= total:
            self.inL[:] = left[p:p + n]
            self.inR[:] = right[p:p + n]
        else:                                    # wrap around the loop end (loop may be shorter than a block)
            idx = [(p + k) % total for k in range(n)]
            self.inL[:] = array.array("f", (left[k] for k in idx))
            self.inR[:] = array.array("f", (right[k] for k in idx))
        if not self.paused:
            self.pos = (p + n) % total
        t = self.plugin.time
        t.tempo = self.bpm
        t.flags = kVstTempoValid | kVstPpqPosValid | kVstBarsValid | kVstTimeSigValid | \
            (kVstTransportPlaying if self.playing_transport else 0)
        if self.bypass:
            self.outL[:], self.outR[:] = self.inL, self.inR
        else:
            self.plugin.fx.processReplacing(self.plugin.ptr, self.inputs, self.outputs, n)
        beats = n / self.sr * self.bpm / 60.0
        if self.playing_transport:
            t.samplePos += n
            t.ppqPos += beats
            t.barStartPos = t.ppqPos - (t.ppqPos % 4.0)
        self.inter[0::2] = self.outL
        self.inter[1::2] = self.outR
        self.blocks_done += 1

    def start(self):
        fmt = WAVEFORMATEX(3, 2, int(self.sr), int(self.sr) * 8, 8, 32, 0)   # 3 = IEEE float
        self.event = kernel32.CreateEventW(None, False, False, None)
        self.hwo = ctypes.c_void_p()
        r = winmm.waveOutOpen(ctypes.byref(self.hwo), WAVE_MAPPER, ctypes.byref(fmt), self.event, 0, CALLBACK_EVENT)
        if r != 0:
            raise RuntimeError(f"Audio-Ausgabe ließ sich nicht öffnen (waveOutOpen Fehler {r})")
        nbytes = 8 * self.block
        self.mem = [ctypes.create_string_buffer(nbytes) for _ in range(self.nbuf)]
        self.hdrs = [WAVEHDR() for _ in range(self.nbuf)]
        for h, m in zip(self.hdrs, self.mem):
            h.lpData, h.dwBufferLength = ctypes.cast(m, ctypes.c_void_p), nbytes
            winmm.waveOutPrepareHeader(self.hwo, ctypes.byref(h), ctypes.sizeof(WAVEHDR))
        self.running = True
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _submit(self, i):
        self.render()
        ctypes.memmove(self.mem[i], self.inter.buffer_info()[0], 8 * self.block)
        winmm.waveOutWrite(self.hwo, ctypes.byref(self.hdrs[i]), ctypes.sizeof(WAVEHDR))

    def _run(self):
        try:
            for i in range(self.nbuf):
                self._submit(i)
            nxt = 0
            while self.running:
                kernel32.WaitForSingleObject(self.event, 50)
                while self.running and (self.hdrs[nxt].dwFlags & WHDR_DONE):
                    self._submit(nxt)
                    nxt = (nxt + 1) % self.nbuf
        except Exception as e:                   # surface errors in the GUI instead of dying silently
            self.error = e
            self.running = False

    def stop(self):
        if not self.thread:
            return
        self.running = False
        self.thread.join(timeout=2)
        self.thread = None
        winmm.waveOutReset(self.hwo)
        for h in self.hdrs:
            winmm.waveOutUnprepareHeader(self.hwo, ctypes.byref(h), ctypes.sizeof(WAVEHDR))
        winmm.waveOutClose(self.hwo)
        kernel32.CloseHandle(self.event)


# ---------------------------------------------------------------------------
# GUI
# ---------------------------------------------------------------------------
def knob_mapping(dll_path):
    """Reads knobs/shiftKnobs from plugins/<Name>/plugin.json next to build/native/<dll>."""
    pj = os.path.join(os.path.dirname(os.path.abspath(dll_path)), "..", "..", "plugin.json")
    try:
        with open(pj, encoding="utf-8") as f:
            j = json.load(f)
    except (OSError, ValueError):
        return {}
    m = {}
    for prefix, key in (("K", "knobs"), ("SHIFT+K", "shiftKnobs")):
        for n, k in enumerate(j.get(key, []), 1):
            m[int(k["parameter"])] = f"{prefix}{n}"
    return m


class App:
    def __init__(self, root, plugin, engine, wav_path, mapping):
        self.root, self.pl, self.en, self.mapping = root, plugin, engine, mapping
        self.updating = False
        root.title(f"Live-Test: {plugin.vendor} {plugin.name}".strip())
        root.protocol("WM_DELETE_WINDOW", self.quit)

        top = ttk.Frame(root, padding=8); top.pack(fill="x")
        ttk.Label(top, text=f"{plugin.vendor} – {plugin.name}", font=("Segoe UI", 13, "bold")).grid(
            row=0, column=0, columnspan=6, sticky="w")
        self.wav_label = ttk.Label(top, text=""); self.wav_label.grid(row=1, column=0, columnspan=6, sticky="w")

        ttk.Label(top, text="Preset:").grid(row=2, column=0, sticky="w", pady=(6, 0))
        self.programs = plugin.program_names()
        self.prog = ttk.Combobox(top, values=self.programs, state="readonly", width=22)
        if self.programs:
            self.prog.current(max(0, plugin.dispatch(effGetProgram)))
        self.prog.bind("<<ComboboxSelected>>", lambda e: self.load_program(self.prog.current()))
        self.prog.grid(row=2, column=1, sticky="w", pady=(6, 0))

        ttk.Label(top, text="BPM:").grid(row=2, column=2, sticky="e", padx=(12, 2), pady=(6, 0))
        self.bpm = tk.DoubleVar(value=engine.bpm)
        sp = ttk.Spinbox(top, from_=40, to=240, increment=1, width=6, textvariable=self.bpm,
                         command=self.apply_bpm)
        sp.bind("<Return>", lambda e: self.apply_bpm()); sp.bind("<FocusOut>", lambda e: self.apply_bpm())
        sp.grid(row=2, column=3, sticky="w", pady=(6, 0))

        row3 = ttk.Frame(top); row3.grid(row=3, column=0, columnspan=6, sticky="w", pady=(6, 0))
        self.transport = tk.BooleanVar(value=False)
        ttk.Checkbutton(row3, text="MPC läuft (Transport)", variable=self.transport,
                        command=lambda: setattr(engine, "playing_transport", self.transport.get())).pack(side="left")
        self.bypass = tk.BooleanVar(value=False)
        ttk.Checkbutton(row3, text="Bypass (Original hören)", variable=self.bypass,
                        command=lambda: setattr(engine, "bypass", self.bypass.get())).pack(side="left", padx=12)
        self.sample_only = tk.BooleanVar(value=bool(mapping))
        if mapping:
            ttk.Checkbutton(row3, text="Nur MPC-Sample-Regler", variable=self.sample_only,
                            command=self.toggle_sample_mode).pack(side="left")

        row4 = ttk.Frame(top); row4.grid(row=4, column=0, columnspan=6, sticky="w", pady=(8, 0))
        self.pause_btn = ttk.Button(row4, text="⏸ Pause", width=10, command=self.toggle_pause)
        self.pause_btn.pack(side="left", padx=(0, 12))
        ttk.Label(row4, text="Quelle:").pack(side="left")
        self.wav = None                          # (path, sr, left, right) once a WAV is loaded
        self.source = tk.StringVar(value="wav" if wav_path else "120")
        for f in SINES:
            ttk.Radiobutton(row4, text=f"Sinus {f} Hz", value=str(f), variable=self.source,
                            command=self.apply_source).pack(side="left", padx=3)
        self.wav_radio = ttk.Radiobutton(row4, text="WAV", value="wav", variable=self.source,
                                         command=self.apply_source, state="disabled")
        self.wav_radio.pack(side="left", padx=3)
        ttk.Button(row4, text="WAV öffnen…", command=self.choose_wav).pack(side="left", padx=8)

        self.grid = ttk.Frame(root, padding=(8, 0, 8, 8)); self.grid.pack(fill="both", expand=True)
        self.rows = []
        order = sorted(range(plugin.fx.numParams), key=lambda i: (i not in mapping, i))
        for r, i in enumerate(order):
            tag = mapping.get(i, "")
            name = ttk.Label(self.grid, text=f"{plugin.param_name(i)}", width=12)
            knob = ttk.Label(self.grid, text=tag, width=8, foreground="#b03030")
            var = tk.DoubleVar(value=plugin.get(i))
            steps = plugin.param_steps(i)
            scale = ttk.Scale(self.grid, from_=0.0, to=1.0, variable=var, length=320,
                              command=lambda v, i=i, var=var, steps=steps: self.on_slide(i, var, steps))
            value = ttk.Label(self.grid, text=plugin.param_text(i), width=14)
            self.rows.append((i, name, knob, scale, value, var))
            self.place_row(r, name, knob, scale, value)

        ttk.Label(root, text="Tipp: Klick auf den Regler und dann Pfeiltasten für feine Schritte.",
                  foreground="#666", padding=(8, 0, 8, 8)).pack(anchor="w")
        if wav_path:
            self.wav = (wav_path, engine.sr, *engine.src)
            self.wav_radio.config(state="normal")
        self.set_wav_label()
        if mapping:
            self.toggle_sample_mode()
        self.poll_id = root.after(300, self.poll)

    def place_row(self, r, name, knob, scale, value):
        knob.grid(row=r, column=0, sticky="w")
        name.grid(row=r, column=1, sticky="w")
        scale.grid(row=r, column=2, sticky="we", padx=6, pady=2)
        value.grid(row=r, column=3, sticky="w")

    def set_wav_label(self):
        if self.source.get() == "wav" and self.wav:
            secs = len(self.wav[2]) / self.wav[1]
            text = f"Loop: {os.path.basename(self.wav[0])}  ({secs:.1f} s, {self.wav[1]} Hz)"
        else:
            text = f"Loop: Sinus {self.source.get()} Hz, -6 dBFS ({self.en.sr} Hz)"
        self.wav_label.config(text=text + ("   – PAUSE" if self.en.paused else ""))

    def toggle_pause(self):
        self.en.paused = not self.en.paused
        self.pause_btn.config(text="▶ Weiter" if self.en.paused else "⏸ Pause")
        self.set_wav_label()

    def set_rate(self, sr):
        """Switches the audio stream and the plugin to a new sample rate; True if restarted."""
        if sr == int(self.pl.sr):
            return False
        self.en.stop()
        self.pl.stop(); self.pl.start(sr)
        self.en.sr = sr
        return True

    def apply_source(self):
        if self.source.get() == "wav" and self.wav:
            _, sr, left, right = self.wav
            restart = self.set_rate(sr)
        else:
            sr = int(self.pl.sr)
            left, right = make_sine(sr, float(self.source.get()))
            restart = False
        self.en.set_audio(sr, left, right)
        if restart:
            self.en.start()
        self.set_wav_label()

    def on_slide(self, i, var, steps):
        if self.updating:
            return
        v = var.get()
        if steps:                                  # switches and choices snap to their positions
            v = round(v * steps) / steps
            if abs(var.get() - v) > 1e-6:
                self.updating = True; var.set(v); self.updating = False
        self.pl.set(i, v)
        self.refresh_text(i)

    def refresh_text(self, i):
        for (j, _, _, _, value, _) in self.rows:
            if j == i:
                value.config(text=self.pl.param_text(i))

    def refresh_all(self):
        self.updating = True
        for (i, _, _, _, value, var) in self.rows:
            var.set(self.pl.get(i))
            value.config(text=self.pl.param_text(i))
        self.updating = False

    def load_program(self, idx):
        self.pl.set_program(idx)
        self.refresh_all()

    def toggle_sample_mode(self):
        on = self.sample_only.get()
        if on:                                     # the MPC Sample keeps program 0 for every hidden parameter
            self.prog.current(0); self.load_program(0)
            self.prog.config(state="disabled")
        else:
            self.prog.config(state="readonly")
        r = 0
        for (i, name, knob, scale, value, _) in self.rows:
            if on and i not in self.mapping:
                for w in (name, knob, scale, value):
                    w.grid_remove()
            else:
                self.place_row(r, name, knob, scale, value)
            r += 1

    def apply_bpm(self):
        try:
            self.en.bpm = min(300.0, max(20.0, float(self.bpm.get())))
        except (tk.TclError, ValueError):
            pass

    def choose_wav(self):
        path = filedialog.askopenfilename(title="WAV-Datei wählen", filetypes=[("WAV", "*.wav"), ("Alle", "*.*")])
        if not path:
            return
        try:
            sr, left, right = read_wav(path)
        except Exception as e:
            messagebox.showerror("WAV", str(e)); return
        self.wav = (path, sr, left, right)
        self.wav_radio.config(state="normal")
        self.source.set("wav")
        self.apply_source()

    def poll(self):
        if self.en.error:
            messagebox.showerror("Audio", f"Audio-Fehler: {self.en.error}")
            self.en.error = None
        self.poll_id = self.root.after(300, self.poll)

    def quit(self):
        self.root.after_cancel(self.poll_id)
        self.en.stop()
        self.pl.close()
        self.root.destroy()


def main():
    ap = argparse.ArgumentParser(description="WAV im Loop durch ein Effekt-Plugin abspielen und live regeln.")
    ap.add_argument("plugin", nargs="?", help="Plugin-DLL, z. B. plugins/Crusher/build/native/crusher.dll")
    ap.add_argument("wav", nargs="?", help="WAV-Datei, die im Loop läuft (ohne: Sinus 120 Hz)")
    ap.add_argument("--bpm", type=float, default=90.0, help="Tempo für tempo-synchrone Effekte (Standard 90)")
    ap.add_argument("--block", type=int, default=512, help="Blockgröße in Samples (Standard 512)")
    ap.add_argument("--buffers", type=int, default=4, help="Anzahl Audio-Puffer; höher = stabiler, mehr Latenz")
    ap.add_argument("--autoclose", type=float, default=0, help=argparse.SUPPRESS)   # for automated tests
    a = ap.parse_args()
    if sys.platform != "win32":
        sys.exit("live_host.py läuft nur unter Windows.")

    root = tk.Tk()
    plugin_path, wav_path = a.plugin, a.wav
    if not plugin_path:
        plugin_path = filedialog.askopenfilename(title="Plugin-DLL wählen (build/native/*.dll)",
                                                 filetypes=[("Plugin", "*.dll")])
    if not plugin_path:
        root.destroy(); return

    try:
        if wav_path:
            sr, left, right = read_wav(wav_path)
        else:
            sr = 44100
            left, right = make_sine(sr, 120.0)
        plugin = Plugin(plugin_path, sr, a.block)
    except Exception as e:
        messagebox.showerror("Start", str(e)); root.destroy(); sys.exit(1)
    if plugin.fx.numInputs < 2 or plugin.fx.numOutputs < 2:
        messagebox.showerror("Start", "Das ist kein Stereo-Effekt (Instrumente werden nicht unterstützt).")
        plugin.close(); root.destroy(); sys.exit(1)

    engine = Engine(plugin, a.block, max(2, a.buffers))
    engine.bpm = a.bpm
    engine.set_audio(sr, left, right)
    app = App(root, plugin, engine, wav_path, knob_mapping(plugin_path))
    engine.start()
    if a.autoclose:
        root.after(int(a.autoclose * 1000), lambda: (print(f"blocks={engine.blocks_done} error={engine.error}"),
                                                     app.quit()))
    root.mainloop()


if __name__ == "__main__":
    main()
