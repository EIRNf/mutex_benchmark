"""What each registered lock is: Phase 1 of LOCK_PERFORMANCE_PLAN.md.

    python -m scripts inventory [--build DIR ...] [--no-build] [--table-only]

Three sources go into inventory/LOCK_INVENTORY.md and inventory/lock_inventory.csv:

- **The probe** (apps/lock_inventory): the class behind each registered name
  (so aliases show up), where its lock() and unlock() are in the library, and
  the heap bytes it asks for at 1-64 threads.
- **The disassembly** of the lock library, from those two entry points and
  every function they call: atomic read-modify-write instructions, fences,
  spin hints, calls that yield, sleep, block in the OS or allocate, and
  static or thread-local data (state shared by every instance of the type).
  This is what the compiler produced, not what the comments say.
- **inventory/catalog.toml**: what needs reading the source: family, design,
  ordering, the designed wait policy, known issues.

Facts depend on the platform and compiler, so each build folder's facts are
saved as inventory/facts/<os>-<arch>.csv and the table shows a column per
saved platform. Running this on another host adds that host's file.
"""

from __future__ import annotations

import csv
import io
import os
import platform
import re
import subprocess
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path

INVENTORY_DIR = Path("inventory")
CATALOG = INVENTORY_DIR / "catalog.toml"
FACTS_DIR = INVENTORY_DIR / "facts"
TABLE = INVENTORY_DIR / "LOCK_INVENTORY.md"
CSV_OUT = INVENTORY_DIR / "lock_inventory.csv"
BEHAVIOUR = INVENTORY_DIR / "behaviour_groups.csv"  # written by `characterize --save-groups`

PROBE = Path("apps") / "lock_inventory" / "lock_inventory"
LIBRARY_NAMES = ("libutils.dylib", "libutils.so")
THREAD_COUNTS = (1, 8, 64)  # shown in the table; the probe measures more

FAMILIES = {  # catalog family -> heading, in table order
    "control": "Controls",
    "system": "System and library locks",
    "spin": "Test-and-set spin locks",
    "ticket": "Ticket and array locks",
    "queue": "Queue locks",
    "hierarchical": "Hierarchical and cohort locks (topology not yet real)",
    "software": "Software mutual exclusion (classic)",
    "elevator": "Elevator locks",
    "network": "Counting-network locks",
    "counting": "Linearizable and overtaking counting locks",
}
ORDERINGS = ("FIFO", "bounded overtaking", "starvation-free", "deadlock-free only", "unfair", "none")

# Designed wait policy -> what lock()'s reachable code must contain (its wait classes).
WAITS = {
    "pure spin": lambda built: not built & {"yield", "sleep", "OS wait"},
    "spin then yield": lambda built: "yield" in built,
    "yield": lambda built: "yield" in built,
    "backoff": lambda built: "yield" in built,
    "block": lambda built: "OS wait" in built,
    "poll": lambda built: bool(built & {"OS wait", "yield", "sleep"}),
    "sleep": lambda built: "sleep" in built,
    "OS lock": lambda built: "OS wait" in built,
    "none": lambda built: not built,
}


class InventoryError(RuntimeError):
    pass


# ── the probe ────────────────────────────────────────────────────────────────

@dataclass
class ProbeResult:
    arch: str
    compiler: str
    rows: list[dict]  # one per (name, thread count)


def parse_probe(text: str) -> ProbeResult:
    meta = {}
    lines = text.splitlines()
    while lines and lines[0].startswith("#"):
        meta.update(dict(re.findall(r'(\w+)=("[^"]*"|\S+)', lines.pop(0))))
    rows = list(csv.DictReader(io.StringIO("\n".join(lines))))
    if not rows:
        raise InventoryError("the probe printed no locks")
    return ProbeResult(meta.get("arch", "unknown"), meta.get("compiler", "").strip('"'), rows)


def run_probe(build_dir: Path) -> ProbeResult:
    probe = build_dir / PROBE
    if not probe.exists():
        raise InventoryError(f"{probe} not found; build it with: meson compile -C {build_dir} lock_inventory")
    done = subprocess.run([str(probe)], capture_output=True, text=True)
    result = parse_probe(done.stdout)
    if done.returncode != 0:
        failed = sorted({row["name"] for row in result.rows if row["status"] != "ok"})
        print(f"note: the probe could not exercise {', '.join(failed)}", file=sys.stderr)
    return result


# ── the disassembly ──────────────────────────────────────────────────────────

@dataclass
class Instruction:
    address: int
    mnemonic: str
    operands: str
    comment: str
    lock_prefix: bool = False


@dataclass
class Function:
    name: str
    start: int
    instructions: list[Instruction] = field(default_factory=list)

    @property
    def end(self) -> int:
        return self.instructions[-1].address + 1 if self.instructions else self.start


@dataclass
class Binary:
    arch: str
    functions: dict[int, Function]
    by_name: dict[str, int]
    sections: list[tuple[str, int, int]]
    symbols: dict[str, int]  # demangled and raw names -> address

    def section_of(self, address: int) -> str | None:
        for name, start, end in self.sections:
            if start <= address < end:
                return name
        return None

    def symbol_at(self, address: int) -> str | None:
        best = None
        for name, at in self.symbols.items():
            if at == address and (best is None or len(name) < len(best)):
                best = name
        return best

    def function_containing(self, address: int) -> Function | None:
        if address in self.functions:
            return self.functions[address]
        starts = self._starts()
        lo, hi = 0, len(starts)
        while lo < hi:
            mid = (lo + hi) // 2
            if starts[mid] <= address:
                lo = mid + 1
            else:
                hi = mid
        if lo == 0:
            return None
        fn = self.functions[starts[lo - 1]]
        return fn if address < fn.end + 16 else None

    def _starts(self) -> list[int]:
        if not hasattr(self, "_sorted_starts"):
            self._sorted_starts = sorted(self.functions)
        return self._sorted_starts


THREAD_LOCAL_SECTIONS = {"__thread_vars", "__thread_data", "__thread_bss", ".tdata", ".tbss"}
MUTABLE_SECTIONS = {"__data", "__bss", "__common", ".data", ".bss"}

_HEADER_ELF = re.compile(r"^([0-9a-f]+) <(.+)>:\s*$")
_HEADER_MACHO = re.compile(r"^(\S+):\s*$")
_INSTRUCTION = re.compile(r"^\s+([0-9a-f]+):\s+(.*)$")
_SECTION = re.compile(r"^\s*\d+\s+(\S+)\s+([0-9a-f]+)\s+([0-9a-f]+)")


def demangle(names) -> dict[str, str]:
    """Readable names for Mach-O symbols (which carry an extra leading underscore)."""
    names = sorted(set(names))
    if not names:
        return {}
    plain = [n[1:] if n.startswith("_") else n for n in names]
    done = subprocess.run(["c++filt", "-n"], input="\n".join(plain) + "\n",
                          capture_output=True, text=True, check=True)
    return dict(zip(names, done.stdout.splitlines()))


def _objdump(*args) -> str:
    done = subprocess.run(["objdump", *args], capture_output=True, text=True)
    if done.returncode != 0:
        raise InventoryError(f"objdump {' '.join(args)} failed: {done.stderr.strip()}")
    return done.stdout


def find_library(build_dir: Path) -> Path:
    for name in LIBRARY_NAMES:
        path = build_dir / "lib" / "utils" / name
        if path.exists():
            return path
    raise InventoryError(f"no lock library ({' or '.join(LIBRARY_NAMES)}) under {build_dir}/lib/utils")


def disassemble(library: Path, arch: str) -> Binary:
    macho = library.suffix == ".dylib"
    if macho:
        extra = ["--mattr=+v8.5a"] if arch == "arm64" else []
        text = _objdump("--macho", "-d", "--no-show-raw-insn", *extra, str(library))
        headers = _objdump("--macho", "--section-headers", str(library))
        symbol_text = _objdump("-t", str(library))
    else:
        text = _objdump("-d", "-C", "--no-show-raw-insn", "-w", str(library))
        headers = _objdump("-h", str(library))
        symbol_text = _objdump("-t", "-C", str(library))
    return parse_disassembly(text, headers, symbol_text, arch, macho=macho)


def parse_disassembly(text: str, headers: str, symbol_text: str, arch: str, *, macho: bool) -> Binary:
    sections = []
    for line in headers.splitlines():
        match = _SECTION.match(line)
        if match:
            name, size, start = match.group(1), int(match.group(2), 16), int(match.group(3), 16)
            sections.append((name, start, start + size))

    raw_functions: list[list] = []  # [name, start address or None, instructions]
    pending_lock = False
    for line in text.splitlines():
        match = _INSTRUCTION.match(line)
        if match and raw_functions:
            instruction = _parse_instruction(int(match.group(1), 16), match.group(2), arch, macho=macho)
            if instruction is None:  # a bare `lock` prefix line
                pending_lock = True
                if raw_functions[-1][1] is None and not raw_functions[-1][2]:
                    raw_functions[-1][1] = int(match.group(1), 16)
                continue
            instruction.lock_prefix = instruction.lock_prefix or pending_lock
            pending_lock = False
            raw_functions[-1][2].append(instruction)
            continue
        header = _HEADER_ELF.match(line) or (_HEADER_MACHO.match(line) if macho else None)
        if header and not line.startswith(("(", "Disassembly")):
            if header.re is _HEADER_ELF:
                raw_functions.append([header.group(2), int(header.group(1), 16), []])
            else:
                raw_functions.append([header.group(1), None, []])

    symbols: dict[str, int] = {}
    raw_symbols = []
    for line in symbol_text.splitlines():
        if "*UND*" in line:
            continue  # imported, not defined here
        if macho:  # llvm: ADDRESS FLAGS SECTION NAME
            parts = line.split()
            if len(parts) >= 3 and re.fullmatch(r"[0-9a-f]{8,16}", parts[0]):
                raw_symbols.append((parts[-1], int(parts[0], 16)))
            continue
        # GNU: ADDRESS FLAGS(7) SECTION<tab>SIZE [VERSION] NAME, the name demangled (may hold spaces)
        match = re.match(r"^([0-9a-f]{8,16}) .{7} (\S+)\s+[0-9a-f]+\s+(?:\.hidden\s+)?(.+)$", line)
        if match:
            raw_symbols.append((match.group(3).strip(), int(match.group(1), 16)))
    names = demangle([n for n, _, _ in raw_functions] + [n for n, _ in raw_symbols]) if macho else {}
    for raw, address in raw_symbols:
        symbols[raw] = address
        symbols[names.get(raw, raw)] = address

    functions: dict[int, Function] = {}
    by_name: dict[str, int] = {}
    for raw, start, instructions in raw_functions:
        if not instructions:
            continue
        start = instructions[0].address if start is None else start
        name = names.get(raw, raw)
        functions.setdefault(start, Function(name, start, instructions))
        by_name.setdefault(name, start)
        by_name.setdefault(raw, start)  # Mach-O branches name their target by its raw symbol
    if not functions:
        raise InventoryError("the disassembly has no functions")
    if macho:  # stub names in comments are mangled
        stub_names = {i.comment[len("symbol stub for: "):] for f in functions.values() for i in f.instructions
                      if i.comment.startswith("symbol stub for: ")}
        readable = demangle(stub_names)
        for fn in functions.values():
            for ins in fn.instructions:
                if ins.comment.startswith("symbol stub for: "):
                    ins.comment = "symbol stub for: " + readable.get(ins.comment[17:], ins.comment[17:])
    return Binary(arch, functions, by_name, sections, symbols)


def _parse_instruction(address: int, text: str, arch: str, *, macho: bool) -> Instruction | None:
    comment = ""
    if arch == "arm64":
        if " ; " in text or "\t; " in text:
            text, _, comment = re.split(r"(\s;\s)", text, maxsplit=1)
        elif "//" in text:
            text, _, comment = text.partition("//")
    else:
        inline_comment = re.search(r"\s+#+\s*", text)
        if inline_comment:
            comment = text[inline_comment.end():]
            text = text[:inline_comment.start()]
    text, comment = text.strip(), comment.strip()
    parts = text.split(None, 1)
    if not parts:
        return Instruction(address, "", "", comment)
    mnemonic, operands = parts[0], parts[1].strip() if len(parts) > 1 else ""
    lock_prefix = False
    if arch != "arm64":
        while mnemonic in ("lock", "notrack", "rex64", "data16", "cs", "ds"):
            if mnemonic == "lock":
                lock_prefix = True
            if not operands:
                return None if mnemonic == "lock" else Instruction(address, mnemonic, "", comment)
            parts = operands.split(None, 1)
            mnemonic, operands = parts[0], parts[1].strip() if len(parts) > 1 else ""
    return Instruction(address, mnemonic, operands, comment, lock_prefix)


# ── what the reachable code does ─────────────────────────────────────────────

RMW_KINDS = ("CAS", "fetch-add", "exchange", "fetch-or", "fetch-and", "fetch-xor",
             "fetch-max/min", "bit test-and-set", "LL/SC")

_ARM_RMW = [
    (re.compile(r"^casp?(a|l|al)?[bh]?$"), "CAS"),
    (re.compile(r"^(ld|st)add(a|l|al)?[bh]?$"), "fetch-add"),
    (re.compile(r"^(ld|st)clr(a|l|al)?[bh]?$"), "fetch-and"),
    (re.compile(r"^(ld|st)set(a|l|al)?[bh]?$"), "fetch-or"),
    (re.compile(r"^(ld|st)eor(a|l|al)?[bh]?$"), "fetch-xor"),
    (re.compile(r"^(ld|st)[su](max|min)(a|l|al)?[bh]?$"), "fetch-max/min"),
    (re.compile(r"^swp(a|l|al)?[bh]?$"), "exchange"),
    (re.compile(r"^(ld|st)a?xp?r[bh]?$|^stlxp?r[bh]?$"), "LL/SC"),
]
_X86_LOCKED = [
    (re.compile(r"^cmpxchg"), "CAS"),
    (re.compile(r"^(xadd|add|sub|inc|dec)"), "fetch-add"),
    (re.compile(r"^or"), "fetch-or"),
    (re.compile(r"^and"), "fetch-and"),
    (re.compile(r"^xor"), "fetch-xor"),
    (re.compile(r"^bt[src]"), "bit test-and-set"),
    (re.compile(r"^xchg"), "exchange"),
]
_ARM_HINTS = {"yield", "wfe", "wfet", "sev", "sevl"}
_X86_HINTS = {"pause", "umwait", "tpause", "umonitor", "monitor", "mwait"}

CALL_CLASSES = [  # (class, pattern on the callee's readable name)
    ("yield", re.compile(r"^(sched_yield|pthread_yield|thrd_yield)$|this_thread::yield")),
    ("sleep", re.compile(r"^(nanosleep|usleep|sleep|clock_nanosleep)$|sleep_for|sleep_until")),
    ("OS wait", re.compile(r"atomic_wait|__libcpp_atomic_monitor|__ulock_wait|os_sync_wait|platform_wait"
                           r"|^syscall$|futex|^pthread_cond_(timed)?wait$|^pthread_mutex_lock$|^sem_(timed)?wait$"
                           r"|^os_unfair_lock_lock|semaphore_wait|try_acquire_for|^std::__1::mutex::lock|std::mutex::lock")),
    ("wake", re.compile(r"atomic_notify|__ulock_wake|os_sync_wake|platform_notify|^pthread_cond_(signal|broadcast)$"
                        r"|^pthread_mutex_unlock$|^sem_post$|^os_unfair_lock_unlock|semaphore_signal"
                        r"|^std::__1::mutex::unlock|std::mutex::unlock")),
    ("heap", re.compile(r"^(malloc|calloc|realloc|free|posix_memalign|aligned_alloc|memalign)$|^operator (new|delete)")),
    ("clock", re.compile(r"clock_gettime|mach_absolute_time|gettimeofday|::now\(\)")),
    ("throws", re.compile(r"__cxa_throw|__cxa_allocate_exception|__throw_|__assert_rtn|__assert_fail")),
]
_TLS_HELPERS = re.compile(r"__tls_get_addr|__tlv_get_addr|__emutls")
_X86_STACK_GUARD = re.compile(r"%fs:0x28\b")


@dataclass
class CodeFacts:
    rmw: set[str] = field(default_factory=set)
    fences: int = 0
    hints: set[str] = field(default_factory=set)
    calls: dict[str, set[str]] = field(default_factory=dict)  # class -> callees
    other_calls: set[str] = field(default_factory=set)
    indirect_calls: int = 0
    static_data: set[str] = field(default_factory=set)
    thread_local: set[str] = field(default_factory=set)
    functions: int = 0

    def call_classes(self) -> set[str]:
        return set(self.calls)


def analyse(binary: Binary, entry: int) -> CodeFacts:
    """Facts about the code reachable from `entry` through direct calls and jumps."""
    facts = CodeFacts()
    seen: set[int] = set()
    stack = [entry]
    while stack:
        start = stack.pop()
        if start in seen or start not in binary.functions:
            continue
        seen.add(start)
        fn = binary.functions[start]
        recent: list[tuple[str, str | None]] = []  # (register, section) of recent address loads
        pages: dict[str, tuple[int, int]] = {}      # arm64 adrp: register -> (page, index)
        tls_descriptors: set[str] = set()           # arm64: registers holding a thread_local descriptor
        tls_getters: set[str] = set()               # arm64: registers holding its getter
        for index, ins in enumerate(fn.instructions):
            _classify_atomic(binary.arch, ins, facts)
            refs = _data_refs(binary, ins, pages, index)
            calls_tls_getter = ins.operands.strip() in tls_getters  # before the call clears registers
            if binary.arch == "arm64":
                _track_tls_registers(ins, refs, tls_descriptors, tls_getters)
            for name, section in refs:
                if section in THREAD_LOCAL_SECTIONS:
                    facts.thread_local.add(name)
                elif section in MUTABLE_SECTIONS:
                    facts.static_data.add(name)
            recent = (recent + [(ins.operands, s) for _, s in refs])[-4:]
            target, callee, indirect = _branch(binary.arch, ins)
            if indirect:
                if (any(s in THREAD_LOCAL_SECTIONS for _, s in recent) or "tlsdesc" in ins.comment
                        or calls_tls_getter):
                    recent = []  # the thread-local getter; only the first call after the access
                    continue
                facts.indirect_calls += 1
                continue
            if callee is not None:
                if _TLS_HELPERS.search(callee):
                    facts.thread_local.add("(thread-local access)")
                elif callee in binary.by_name:
                    stack.append(binary.by_name[callee])
                else:
                    _record_call(facts, callee)
                continue
            if target is not None and not (fn.start <= target < fn.end):
                other = binary.function_containing(target)
                if other is not None:
                    stack.append(other.start)
            if (binary.arch != "arm64" and "%fs:" in ins.operands
                    and not _X86_STACK_GUARD.search(ins.operands)):
                facts.thread_local.add("(thread-local access)")
    facts.functions = len(seen)
    return facts


_ARM_CALLER_SAVED = {f"x{i}" for i in range(19)}


def _track_tls_registers(ins: Instruction, refs, descriptors: set[str], getters: set[str]) -> None:
    """Follow a Mach-O thread_local access on arm64: descriptor address -> getter -> blr.

    The compiler often keeps the descriptor in a callee-saved register and
    reloads or reuses its getter much later, so track both registers."""
    destination = ins.operands.split(",")[0].strip()
    if ins.mnemonic in ("bl", "blr"):
        descriptors -= _ARM_CALLER_SAVED
        getters -= _ARM_CALLER_SAVED
        return
    tls = any(section in THREAD_LOCAL_SECTIONS for _, section in refs)
    if ins.mnemonic == "add" and tls:
        descriptors.add(destination)
    elif ins.mnemonic == "ldr":
        base = re.search(r"\[(x\d+)\]", ins.operands)
        if tls or (base and base.group(1) in descriptors):
            getters.add(destination)
        else:
            descriptors.discard(destination)
            getters.discard(destination)
    elif ins.mnemonic == "mov" and ins.operands.split(",")[-1].strip() in descriptors:
        descriptors.add(destination)


def _record_call(facts: CodeFacts, callee: str) -> None:
    for name, pattern in CALL_CLASSES:
        if pattern.search(callee):
            facts.calls.setdefault(name, set()).add(callee)
            return
    facts.other_calls.add(callee)


def _classify_atomic(arch: str, ins: Instruction, facts: CodeFacts) -> None:
    m = ins.mnemonic
    if arch == "arm64":
        if m in ("dmb", "dsb"):
            facts.fences += 1
        elif m in _ARM_HINTS:
            facts.hints.add(m)
        else:
            for pattern, kind in _ARM_RMW:
                if pattern.match(m):
                    facts.rmw.add(kind)
                    return
        return
    if m in ("mfence", "sfence", "lfence"):
        facts.fences += 1
    elif m in _X86_HINTS:
        facts.hints.add(m)
    elif ins.lock_prefix:
        if "%rsp" in ins.operands or "%esp" in ins.operands:
            facts.fences += 1  # lock add $0, (%rsp): the Fence() macro / seq_cst fence
            return
        for pattern, kind in _X86_LOCKED:
            if pattern.match(m):
                facts.rmw.add(kind)
                return
        facts.rmw.add("locked " + m)
    elif m.startswith("xchg") and "(" in ins.operands:
        facts.rmw.add("exchange")  # xchg with memory is always locked (also a seq_cst store)


_HEX = re.compile(r"^(?:0x)?([0-9a-f]+)$")


def _branch(arch: str, ins: Instruction) -> tuple[int | None, str | None, bool]:
    """(target address, external callee name, is an indirect call) for a branch."""
    m, ops, comment = ins.mnemonic, ins.operands, ins.comment
    if arch == "arm64":
        if m == "blr":
            return None, None, True
        if not (m in ("b", "bl", "cbz", "cbnz", "tbz", "tbnz") or m.startswith("b.")):
            return None, None, False
    else:
        if not (m.startswith(("call", "jmp")) or re.match(r"^j[a-z]{1,3}$", m)):
            return None, None, False
        if ops.startswith("*"):
            return None, None, m.startswith("call")
    if comment.startswith("symbol stub for: "):
        return None, comment[len("symbol stub for: "):], False
    plt = re.search(r"<(.+)@plt>", ops)
    if plt:
        return None, plt.group(1), False
    plain = ops.split(" <")[0]  # drop a `<symbol>` annotation (demangled names hold commas)
    last = plain.split(",")[-1].strip().split()[0] if plain.strip() else ""
    hexed = _HEX.match(last)
    if hexed:
        return int(hexed.group(1), 16), None, False
    if re.fullmatch(r"[A-Za-z_.$][\w.$]*", last):
        return None, last, False  # a branch to a named symbol
    return None, None, False


_ARM_MEM = re.compile(r"\[(x\d+)(?:,\s*#(-?(?:0x)?[0-9a-f]+))?\]")
_ARM_ADD = re.compile(r"^x\d+,\s*(x\d+),\s*#((?:0x)?[0-9a-f]+)$")


def _data_refs(binary: Binary, ins: Instruction, pages: dict, index: int) -> list[tuple[str, str | None]]:
    """Data addresses an instruction refers to, as (name, section)."""
    refs = []
    pooled = re.match(r"literal pool symbol address: (\S+)", ins.comment)
    if pooled and pooled.group(1) in binary.symbols:  # through the GOT (e.g. a function-local static)
        address = binary.symbols[pooled.group(1)]
        refs.append((binary.symbol_at(address) or pooled.group(1), binary.section_of(address)))
    if binary.arch == "arm64":
        if ins.mnemonic == "adrp":
            address = re.match(r"^0x([0-9a-f]+)$", ins.comment)
            register = ins.operands.split(",")[0].strip()
            if address:
                pages[register] = (int(address.group(1), 16), index)
            return refs
        destination = ins.operands.split(",")[0].strip()
        if ins.mnemonic in ("bl", "blr"):
            pages.clear()  # calls clobber the argument registers
            return refs
        add = _ARM_ADD.match(ins.operands) if ins.mnemonic == "add" else None
        memory = _ARM_MEM.search(ins.operands)
        match = add or memory
        if match and match.group(1) in pages and index - pages[match.group(1)][1] <= 4:
            address = pages[match.group(1)][0] + (int(match.group(2), 0) if match.group(2) else 0)
            refs.append((binary.symbol_at(address) or hex(address), binary.section_of(address)))
            if add:  # the register now holds the full address
                pages[destination] = (address, index)
                return refs
        if destination in pages and not ins.mnemonic.startswith("st"):
            del pages[destination]  # overwritten with something else
        return refs
    for symbol in re.findall(r"([\w.$]+)\(%rip\)", ins.operands):
        if not symbol.startswith(("0x", "-0x")) and symbol in binary.symbols:
            address = binary.symbols[symbol]
            refs.append((binary.symbol_at(address) or symbol, binary.section_of(address)))
    hexed = re.match(r"^(?:0x)?([0-9a-f]+)\b", ins.comment)
    if not refs and hexed and "(%rip)" in ins.operands:
        address = int(hexed.group(1), 16)
        refs.append((binary.symbol_at(address) or hex(address), binary.section_of(address)))
    return refs


# ── per-lock facts for one platform ──────────────────────────────────────────

FACT_COLUMNS = [
    "name", "class", "reported_name", "lock_entry", "unlock_entry",
    "rmw_lock", "rmw_unlock", "fences_lock", "fences_unlock", "hints",
    "waits", "wakes", "heap_calls", "allocations_per_acquisition", "throws",
    "static_data", "thread_local", "indirect_calls", "followed", "other_calls",
    *[f"bytes_{n}" for n in (1, 2, 4, 8, 16, 32, 64)],
]


def platform_facts(build_dir: Path, follow: dict[str, list[str]] | None = None) -> tuple[dict, list[dict]]:
    probe = run_probe(build_dir)
    binary = disassemble(find_library(build_dir), probe.arch)
    meta = {"os": platform.system().lower(), "arch": probe.arch, "compiler": probe.compiler}
    return meta, facts_from(probe, binary, follow or {})


def analyse_following(binary: Binary, entry: int, follow: list[str]) -> tuple[CodeFacts, list[str]]:
    """analyse(), plus the named functions when the code makes indirect calls.

    The catalog names the targets of a lock's virtual calls (read from the
    source), since the disassembly cannot resolve them."""
    facts = analyse(binary, entry)
    if not facts.indirect_calls or not follow:
        return facts, []
    for name in follow:
        if name not in binary.by_name:
            raise InventoryError(f"catalog `follow` names {name!r}, which is not in the disassembly")
        extra = analyse(binary, binary.by_name[name])
        facts.rmw |= extra.rmw
        facts.fences += extra.fences
        facts.hints |= extra.hints
        for kind, callees in extra.calls.items():
            facts.calls.setdefault(kind, set()).update(callees)
        facts.other_calls |= extra.other_calls
        facts.static_data |= extra.static_data
        facts.thread_local |= extra.thread_local
    return facts, list(follow)


def facts_from(probe: ProbeResult, binary: Binary, follow: dict[str, list[str]] | None = None) -> list[dict]:
    follow = follow or {}
    by_name: dict[str, list[dict]] = {}
    for row in probe.rows:
        by_name.setdefault(row["name"], []).append(row)
    out = []
    for name, rows in sorted(by_name.items()):
        first = rows[0]
        if first["status"] != "ok":
            out.append({"name": name, "class": "", "reported_name": f"probe failed: {first['status']}"})
            continue
        lock_at, unlock_at = int(first["lock_offset"], 16), int(first["unlock_offset"], 16)
        lock_fn, unlock_fn = binary.functions.get(lock_at), binary.functions.get(unlock_at)
        if lock_fn is None or unlock_fn is None or "lock" not in lock_fn.name or "unlock" not in unlock_fn.name:
            raise InventoryError(f"{name}: the probe's lock()/unlock() addresses do not match the disassembly "
                                 f"({first['lock_offset']}, {first['unlock_offset']})")
        lock, followed_lock = analyse_following(binary, lock_at, follow.get(name, []))
        unlock, followed_unlock = analyse_following(binary, unlock_at, follow.get(name, []))
        both = [lock, unlock]
        row = {
            "name": name,
            "class": first["class"],
            "reported_name": first["reported_name"],
            "lock_entry": lock_fn.name,
            "unlock_entry": unlock_fn.name,
            "rmw_lock": _join(lock.rmw, RMW_KINDS),
            "rmw_unlock": _join(unlock.rmw, RMW_KINDS),
            "fences_lock": lock.fences,
            "fences_unlock": unlock.fences,
            "hints": _join(lock.hints),  # how lock() waits
            "waits": _join({c for c in lock.call_classes() if c in ("yield", "sleep", "OS wait")}
                           | ({"sleep"} if lock.hints & {"umwait", "tpause", "mwait", "wfet"} else set())),
            "wakes": _join({c for f in both for c in f.call_classes() if c == "wake"}),
            "heap_calls": _join({n for f in both for n in f.calls.get("heap", ())}),
            "allocations_per_acquisition": max(float(r["allocations_per_cycle"]) for r in rows),
            "throws": "yes" if any("throws" in f.calls for f in both) else "",
            "static_data": _join({s for f in both for s in f.static_data}),
            # t_lock_storage is the preload shim's arena, which ALLOCATE consults: not a lock's state.
            "thread_local": _join({s for f in both for s in f.thread_local
                                   if not s.startswith(("__tls_guard", "t_lock_storage"))}),
            "indirect_calls": lock.indirect_calls + unlock.indirect_calls,
            "followed": _join(set(followed_lock) | set(followed_unlock)),
            "other_calls": _join({c for f in both for c in f.other_calls}),
        }
        for r in rows:
            row[f"bytes_{r['threads']}"] = int(r["object_bytes"]) + int(r["init_bytes"])
        out.append(row)
    return out


def _join(items, order=None) -> str:
    items = set(items)
    if order:
        ranked = [k for k in order if k in items] + sorted(items - set(order))
        return ", ".join(ranked)
    return ", ".join(sorted(items))


def facts_path(meta: dict, root: Path = Path(".")) -> Path:
    return root / FACTS_DIR / f"{meta['os']}-{meta['arch']}.csv"


def write_facts(meta: dict, rows: list[dict], path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "w", newline="", encoding="utf-8") as handle:
        handle.write(f"# os={meta['os']} arch={meta['arch']} compiler=\"{meta['compiler']}\"\n")
        writer = csv.DictWriter(handle, fieldnames=FACT_COLUMNS, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)


def read_facts(path: Path) -> tuple[dict, dict[str, dict]]:
    text = path.read_text(encoding="utf-8")
    first, _, body = text.partition("\n")
    meta = {k: v.strip('"') for k, v in re.findall(r'(\w+)=("[^"]*"|\S+)', first)}
    return meta, {row["name"]: row for row in csv.DictReader(io.StringIO(body))}


# ── the catalog and the table ────────────────────────────────────────────────

CATALOG_KEYS = {"file", "family", "design", "ordering", "wait", "wait_detail", "issues", "notes", "follow",
                "rmw_free"}


def load_catalog(path: Path = CATALOG) -> dict[str, dict]:
    with open(path, "rb") as handle:
        catalog = tomllib.load(handle)
    for name, entry in catalog.items():
        unknown = set(entry) - CATALOG_KEYS
        if unknown:
            raise InventoryError(f"catalog entry {name}: unknown keys {sorted(unknown)}")
        if entry.get("family") not in FAMILIES:
            raise InventoryError(f"catalog entry {name}: family must be one of {', '.join(FAMILIES)}")
        if entry.get("ordering") not in ORDERINGS:
            raise InventoryError(f"catalog entry {name}: ordering must be one of {', '.join(ORDERINGS)}")
        if entry.get("wait") not in WAITS:
            raise InventoryError(f"catalog entry {name}: wait must be one of {', '.join(WAITS)}")
    return catalog


def platform_label(meta: dict) -> str:
    arch = {"x86_64": "x86-64", "arm64": "arm64"}.get(meta["arch"], meta["arch"])
    system = {"darwin": "macOS", "linux": "Linux"}.get(meta["os"], meta["os"])
    compiler = re.sub(r"\s*\(.*\)", "", meta.get("compiler", "")).replace("Apple LLVM", "Apple clang")
    return f"{arch} ({system}, {compiler})" if compiler else f"{arch} ({system})"


def aliases(rows: dict[str, dict]) -> dict[str, list[str]]:
    """Class -> registered names, for classes registered under more than one name."""
    by_class: dict[str, list[str]] = {}
    for name, row in rows.items():
        if row.get("class"):
            by_class.setdefault(row["class"], []).append(name)
    return {cls: sorted(names) for cls, names in by_class.items() if len(names) > 1}


def load_behaviour(root: Path = Path(".")) -> tuple[str, dict[str, dict]]:
    """(source suite, lock -> measured behaviour) as `characterize --save-groups` wrote it; empty if absent."""
    path = root / BEHAVIOUR
    if not path.exists():
        return "", {}
    with open(path, encoding="utf-8", newline="") as handle:
        source = handle.readline().removeprefix("# source:").strip()
        return source, {row["lock"]: row for row in csv.DictReader(handle)}


def build_table(catalog: dict[str, dict], platforms: list[tuple[dict, dict[str, dict]]],
                behaviour: dict[str, dict] | None = None) -> list[dict]:
    if not platforms:
        raise InventoryError(f"no platform facts in {FACTS_DIR}; run with --build first")
    reference_meta, reference = platforms[0]
    names = sorted(set().union(*(rows.keys() for _, rows in platforms)))
    missing = [n for n in names if n not in catalog]
    if missing:
        raise InventoryError(f"no catalog entry for {', '.join(missing)} (add them to {CATALOG})")
    alias_of = {}
    for cls, group in aliases(reference).items():
        for name in group:
            alias_of[name] = [n for n in group if n != name]
    table = []
    for name in names:
        entry = catalog[name]
        # A lock added or rewritten since the first platform's facts were taken has no row there
        # (remove a rewritten lock's old row): describe it from the first platform that has one.
        ref = next((rows[name] for _, rows in platforms if name in rows), {})
        row = {
            "name": name,
            "family": entry["family"],
            "class": ref.get("class", ""),
            "same_class_as": ", ".join(alias_of.get(name, [])),
            "reported_name": ref.get("reported_name", ""),
            "design": entry.get("design", ""),
            "ordering": entry["ordering"],
            "behaviour_group": (behaviour or {}).get(name, {}).get("group", ""),
            "behaviour_regimes": (behaviour or {}).get(name, {}).get("regimes", ""),
            "behaviour_barging_regimes": (behaviour or {}).get(name, {}).get("barging_regimes", ""),
            "behaviour_lowest_jain": (behaviour or {}).get(name, {}).get("lowest_jain", ""),
            "behaviour_lowest_slowest_share": (behaviour or {}).get(name, {}).get("lowest_slowest_share", ""),
            "wait": entry["wait"],
            "wait_detail": entry.get("wait_detail", ""),
            "file": entry.get("file", ""),
            "issues": entry.get("issues", ""),
            "notes": entry.get("notes", ""),
            "rmw_free": bool(entry.get("rmw_free", False)),
            "allocations_per_acquisition": ref.get("allocations_per_acquisition", ""),
            "static_data": ref.get("static_data", ""),
            "thread_local": ref.get("thread_local", ""),
        }
        for n in (1, 2, 4, 8, 16, 32, 64):
            row[f"bytes_{n}"] = ref.get(f"bytes_{n}", "")
        for meta, rows in platforms:
            key = f"{meta['os']}-{meta['arch']}"
            facts = rows.get(name, {})
            row[f"facts@{key}"] = "yes" if facts else ""
            for column in ("rmw_lock", "rmw_unlock", "fences_lock", "fences_unlock", "hints", "waits",
                           "wakes", "heap_calls", "indirect_calls", "followed", "throws", "other_calls"):
                row[f"{column}@{key}"] = facts.get(column, "")
        table.append(row)
    return table


def wait_as_built(row: dict, key: str) -> str:
    waits = [w for w in row.get(f"waits@{key}", "").split(", ") if w]
    hints = row.get(f"hints@{key}", "")
    parts = []
    if "OS wait" in waits:
        parts.append("blocks in the OS")
    if "sleep" in waits:
        parts.append("sleeps")
    if "yield" in waits:
        parts.append("yields")
    if hints:
        parts.append("spin hint")
    if parts:
        return ", ".join(parts)
    return "none" if row.get("wait") == "none" else "plain spin"


def calls_library_sync(row: dict, key: str) -> bool:
    """Whether lock()/unlock() call OS or C++ library synchronisation, whose atomics are not analysed."""
    return "OS wait" in built_waits(row, key) or bool(row.get(f"wakes@{key}"))


def rmw_cell(row: dict, key: str) -> str:
    if not has_facts(row, key):
        return "not rerun here"
    lock = row.get(f"rmw_lock@{key}", "") or "none"
    unlock = row.get(f"rmw_unlock@{key}", "") or "none"
    cell = f"{lock} / {unlock}"
    return cell + " (plus library calls, not analysed)" if calls_library_sync(row, key) else cell


def memory_cell(row: dict) -> str:
    values = [row.get(f"bytes_{n}", "") for n in THREAD_COUNTS]
    if any(v == "" for v in values):
        return ""
    return " / ".join(_bytes(int(v)) for v in values)


def growth(row: dict) -> str:
    try:
        b = {n: int(row[f"bytes_{n}"]) for n in (1, 8, 64)}
    except (KeyError, ValueError):
        return ""
    if b[64] == b[1]:
        return "fixed"
    if b[8] == b[1]:
        return "grows past 8"
    ratio = (b[64] - b[1]) / (b[8] - b[1])  # 9 when linear (63 / 7 extra threads)
    if ratio > 15:
        return "superlinear"
    if ratio < 5:
        return "sublinear"
    return "linear"


def _bytes(n: int) -> str:
    if n >= 1 << 20:
        return f"{n / (1 << 20):.1f} MiB"
    if n >= 10 * 1024:
        return f"{n / 1024:.0f} KiB"
    return f"{n} B"


def type_wide_state(row: dict) -> str:
    parts = []
    if row["static_data"]:
        parts.append("static: " + _short_symbols(row["static_data"]))
    if row["thread_local"]:
        parts.append("thread_local: " + _short_symbols(row["thread_local"]))
    return "; ".join(parts)


def _short_symbols(text: str) -> str:
    return ", ".join(s.split("::")[-1] if "::" in s else s for s in text.split(", "))


def built_waits(row: dict, key: str) -> set[str]:
    return {w for w in row.get(f"waits@{key}", "").split(", ") if w}


def has_facts(row: dict, key: str) -> bool:
    """Whether this platform's saved facts cover the lock (older facts lack newer locks)."""
    return row.get(f"facts@{key}", "yes") != ""


def is_rmw_free(row: dict, key: str) -> bool:
    return has_facts(row, key) and not row.get(f"rmw_lock@{key}") and not row.get(f"rmw_unlock@{key}")


def mentions_shared_state(row: dict) -> bool:
    text = f"{row['issues']} {row['notes']}".lower()
    return any(word in text for word in ("single instance", "static", "thread_local", "one lock per process"))


def checks(table: list[dict], keys: list[tuple[str, str]]) -> list[str]:
    """Disagreements between the catalog and the binaries, and gaps in the facts."""
    found = []
    for row in table:
        name = f"`{row['name']}`"
        if not row["class"]:
            found.append(f"{name}: the probe could not exercise it ({row['reported_name']}).")
            continue
        for key, label in keys:
            if not has_facts(row, key):
                continue
            built = built_waits(row, key)
            if f"waits@{key}" in row and not WAITS[row["wait"]](built):
                found.append(f"{name}: designed to wait by *{row['wait']}*, but its `lock()` reaches "
                             f"{', '.join(sorted(built)) or 'no yield, sleep or OS wait'} on {label}.")
            indirect = row.get(f"indirect_calls@{key}", "")
            if indirect not in ("", "0") and not row.get(f"followed@{key}"):
                found.append(f"{name}: {indirect} indirect call(s) on {label} that the analysis cannot follow; "
                             "name their targets in the catalog's `follow`.")
        if row["rmw_free"]:
            for key, label in keys:
                for side in ("lock", "unlock"):
                    found_rmw = row.get(f"rmw_{side}@{key}", "")
                    if found_rmw:
                        found.append(f"{name}: must use only loads, stores and fences (`rmw_free`), but its "
                                     f"`{side}()` reaches {found_rmw} on {label}.")
                if calls_library_sync(row, key):
                    found.append(f"{name}: must use only loads, stores and fences (`rmw_free`), but it calls "
                                 f"OS or library synchronisation on {label}.")
        if (row["static_data"] or row["thread_local"]) and not mentions_shared_state(row):
            found.append(f"{name}: uses state shared by every instance ({type_wide_state(row)}), "
                         "and the catalog does not say so.")
    return found


def summary(table: list[dict], keys: list[tuple[str, str]]) -> list[str]:
    names = [r for r in table if r["class"]]
    classes = {r["class"] for r in names}
    groups: dict[str, list[str]] = {}
    for row in names:
        groups.setdefault(row["class"], []).append(row["name"])
    alias_groups = [g for g in groups.values() if len(g) > 1]
    lines = [
        f"- **{len(table)} registered names, {len(classes)} distinct implementations.** Names that run "
        "the same class: " + ("; ".join(" = ".join(f"`{n}`" for n in g) for g in alias_groups) or "none") + ".",
    ]
    for key, label in keys:
        free = [r["name"] for r in names
                if is_rmw_free(r, key) and r["family"] != "control" and not calls_library_sync(r, key)]
        lines.append(f"- **No atomic read-modify-write in `lock()` or `unlock()` on {label}:** {len(free)}: "
                     + ", ".join(f"`{n}`" for n in free) + ".")
    shared = [r["name"] for r in names if r["static_data"] or r["thread_local"]]
    lines.append("- **State shared by every instance** (static or `thread_local`; not safe to use two "
                 "instances, or to hold two at once): " + ", ".join(f"`{n}`" for n in shared) + ".")
    allocating = [r["name"] for r in names
                  if r["allocations_per_acquisition"] not in ("", "0", "0.0") and float(r["allocations_per_acquisition"]) > 0]
    lines.append("- **Allocate on every acquisition:** " + (", ".join(f"`{n}`" for n in allocating) or "none") + ".")
    key = keys[0][0]
    pure = [r["name"] for r in names if not built_waits(r, key) and r["wait"] != "none"]
    lines.append(f"- **Never yield, sleep or block while waiting** ({keys[0][1]}): a waiter cannot give up its "
                 "core, so these should suffer once threads outnumber cores, as bakery, boulangerie and knuth "
                 "did in the old Mac data: " + ", ".join(f"`{n}`" for n in pure) + ".")
    by_order: dict[str, int] = {}
    for row in names:
        by_order[row["ordering"]] = by_order.get(row["ordering"], 0) + 1
    lines.append("- **Ordering by design:** " + ", ".join(f"{k} {by_order[k]}" for k in ORDERINGS if k in by_order) + ".")
    with_issues = [r["name"] for r in names if r["issues"]]
    lines.append(f"- **Known issues recorded:** {len(with_issues)} names (see the tables).")
    return lines


def behaviour_cell(row: dict) -> str:
    group = row.get("behaviour_group", "")
    if not group:
        return "not measured"
    parts = [group if group == "collapsed" else f"group {group}"]
    if row["behaviour_barging_regimes"] not in ("", "0"):
        parts.append(f"barges in {row['behaviour_barging_regimes']} of {row['behaviour_regimes']} regimes")
    if row["behaviour_lowest_jain"]:
        parts.append(f"lowest Jain {row['behaviour_lowest_jain']}, "
                     f"slowest thread {row['behaviour_lowest_slowest_share']} of the mean")
    return "; ".join(parts)


def behaviour_section(table: list[dict], source: str) -> list[str]:
    groups: dict[str, list[str]] = {}
    for row in table:
        if row.get("behaviour_group"):
            groups.setdefault(row["behaviour_group"], []).append(row["name"])
    if not groups:
        return []
    order = sorted(groups, key=lambda g: (g == "collapsed", int(g) if g.isdigit() else 0))
    lines = ["## Measured behaviour groups", "",
             f"From `{source}`, by `python -m scripts characterize --save-groups` (see "
             "`scripts/characterize.py` for the method). The families below say what a lock is; these "
             "say how it performed. Group numbers mean nothing across runs.", ""]
    lines += [f"- **{'Collapsed' if g == 'collapsed' else 'Group ' + g}:** " +
              ", ".join(f"`{n}`" for n in groups[g]) + "." for g in order]
    return lines + [""]


def wait_cell(row: dict) -> str:
    return f"{row['wait']}: {row['wait_detail']}" if row["wait_detail"] else row["wait"]


def render_markdown(table: list[dict], platforms: list[dict], unbuilt: list[str] = (),
                    behaviour_source: str = "") -> str:
    keys = [(f"{m['os']}-{m['arch']}", platform_label(m)) for m in platforms]
    lines = [
        "# Lock inventory",
        "",
        "Generated by `python -m scripts inventory` from the probe (`apps/lock_inventory`), the",
        "disassembly of the lock library, and `inventory/catalog.toml`. Edit the catalog, not this",
        "file. Phase 1 of `LOCK_PERFORMANCE_PLAN.md`.",
        "",
        "Platforms: " + "; ".join(label for _, label in keys) + ". The x86-64 Linux column, from the",
        "CXL host's own compiler, is added by running the command there.",
        "",
        "## Summary",
        "",
        *summary(table, keys),
        *([f"- **In the catalog but in none of these builds** (registered only with a `-Dinc_<name>` "
           "build flag; see the catalog for what is known): " + ", ".join(f"`{n}`" for n in unbuilt) + "."]
          if unbuilt else []),
        "",
        "## How to read the tables",
        "",
        "- **Runs as**: the C++ class behind the name. Names sharing a class are the same lock.",
        "- **Ordering** (what the design guarantees): FIFO; bounded overtaking (a waiter can be passed",
        "  a bounded number of times); starvation-free (every waiter gets in, no bound); deadlock-free",
        "  only (a waiter can starve); unfair (no ordering at all).",
        "- **Behaviour, measured**: the group the lock's throughput puts it in (next section), whether the",
        "  releasing thread mostly retakes the lock (\"barges\"), and the fairness at all cores, worst over",
        "  the regimes. Ordering above is what the catalog records; where a measurement contradicts the",
        "  design, the catalog records the measurement and the known issues say why.",
        "- **Wait, designed**: from the source. **Wait, built**: what `lock()` reaches in the first",
        "  platform's binary (the first with facts for the lock): a spin hint (`pause`/`yield` instruction), `sched_yield`, a sleep, or an",
        "  OS wait. The two are checked against each other (see Checks).",
        "- **Atomic RMW, lock / unlock**: read-modify-write instructions reachable from `lock()` and",
        "  from `unlock()`, per platform, following direct calls. On x86-64 every sequentially consistent",
        "  store compiles to `xchg`, which shows here as *exchange* even where the algorithm only stores;",
        "  on arm64 such a store is a plain `stlr`. Fences are not counted.",
        f"- **Heap**: bytes the lock asks the heap for at {' / '.join(map(str, THREAD_COUNTS))} threads",
        "  (object plus `init()`, including an 8-byte breach-check cell every lock carries), and how",
        "  that grows with the thread count. Per-thread `thread_local` storage is not on the heap and",
        "  is not counted.",
        "- **Shared by every instance**: static or `thread_local` data that `lock()`/`unlock()` use.",
        "",
    ]
    lines += behaviour_section(table, behaviour_source)
    columns = ["Name", "Runs as", "Design", "Ordering", "Behaviour, measured", "Wait, designed", "Wait, built"] + \
              [f"Atomic RMW, lock / unlock: {label}" for _, label in keys] + \
              ["Heap (1 / 8 / 64 threads)", "Shared by every instance", "Known issues", "Notes"]
    for family, heading in FAMILIES.items():
        rows = [r for r in table if r["family"] == family]
        if not rows:
            continue
        lines += [f"## {heading}", "", "| " + " | ".join(columns) + " |", "|" + "---|" * len(columns)]
        for row in rows:
            runs_as = f"`{row['class']}`"
            if row["same_class_as"]:
                runs_as += " (same as " + ", ".join(f"`{n}`" for n in row["same_class_as"].split(", ")) + ")"
            issues = row["issues"]
            # An alias is the same class as another registered name and reports that name.
            aliases_of = row["same_class_as"].split(", ") if row["same_class_as"] else []
            if (row["reported_name"] and row["reported_name"] != row["name"]
                    and row["reported_name"] not in aliases_of):
                issues = (issues + " " if issues else "") + f"`name()` says \"{row['reported_name']}\"."
            alloc = row["allocations_per_acquisition"]
            if alloc not in ("", "0", "0.0") and float(alloc) > 0:
                issues = (issues + " " if issues else "") + f"{float(alloc):g} heap allocation per acquisition."
            cells = [f"`{row['name']}`", runs_as, row["design"], row["ordering"], behaviour_cell(row), wait_cell(row),
                     wait_as_built(row, next((key for key, _ in keys if has_facts(row, key)), keys[0][0]))]
            cells += [rmw_cell(row, key) for key, _ in keys]
            cells += [f"{memory_cell(row)} ({growth(row)})", type_wide_state(row), issues, row["notes"]]
            lines.append("| " + " | ".join(_cell(c) for c in cells) + " |")
        lines.append("")
    found = checks(table, keys)
    lines += ["## Checks", "",
              "Where the catalog and the binaries disagree, or the analysis has a gap. Empty is good.", ""]
    lines += [f"- {item}" for item in found] or ["- None."]
    lines.append("")
    return "\n".join(lines)


def _cell(text) -> str:
    return str(text).replace("|", "\\|").replace("\n", " ")


def write_table(table: list[dict], platforms: list[dict], root: Path = Path("."),
                unbuilt: list[str] = (), behaviour_source: str = "") -> list[Path]:
    md = root / TABLE
    md.parent.mkdir(parents=True, exist_ok=True)
    md.write_text(render_markdown(table, platforms, unbuilt, behaviour_source), encoding="utf-8")
    out = root / CSV_OUT
    with open(out, "w", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(table[0]))
        writer.writeheader()
        writer.writerows(table)
    return [md, out]


def load_platforms(root: Path = Path(".")) -> list[tuple[dict, dict[str, dict]]]:
    loaded = [read_facts(p) for p in sorted((root / FACTS_DIR).glob("*.csv"))]
    # The target host (Linux x86-64) first: its probe supplies the memory columns.
    return sorted(loaded, key=lambda item: (item[0]["os"] != "linux", item[0]["arch"] != "x86_64"))


def inventory(build_dirs: list[Path], *, build: bool, root: Path = Path(".")) -> list[Path]:
    catalog = load_catalog(root / CATALOG)
    follow = {name: entry.get("follow", []) for name, entry in catalog.items()}
    written = []
    for build_dir in build_dirs:
        if build:
            subprocess.run(["meson", "compile", "-C", str(build_dir), "lock_inventory"], check=True)
        meta, rows = platform_facts(build_dir, follow)
        path = facts_path(meta, root)
        write_facts(meta, rows, path)
        written.append(path)
    platforms = load_platforms(root)
    source, behaviour = load_behaviour(root)
    table = build_table(catalog, platforms, behaviour)
    unbuilt = sorted(set(catalog) - {row["name"] for row in table})
    return written + write_table(table, [meta for meta, _ in platforms], root, unbuilt, source)
