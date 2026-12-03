"""The lock inventory (Phase 1): catalog, disassembly analysis, generated table."""

import re
import unittest
from pathlib import Path

from scripts.inventory import (
    CATALOG,
    TABLE,
    analyse,
    build_table,
    checks,
    growth,
    is_rmw_free,
    load_behaviour,
    load_catalog,
    load_platforms,
    parse_disassembly,
    parse_probe,
    render_markdown,
)

ROOT = Path(__file__).resolve().parents[1]


def registered_names():
    source = (ROOT / "lib" / "utils" / "bench_utils.cpp").read_text()
    table = source[source.index("kMutexTable"):source.index("#undef MK")]
    return set(re.findall(r'\{"([^"]+)",\s*MK\(', table))


class CatalogTests(unittest.TestCase):
    def test_every_registered_name_has_exactly_one_catalog_entry(self):
        catalog = load_catalog(ROOT / CATALOG)
        self.assertEqual(set(catalog), registered_names())
        for name, entry in catalog.items():
            with self.subTest(name=name):
                self.assertTrue((ROOT / "lib" / "lock" / entry["file"]).exists(), entry["file"])
                self.assertTrue(entry.get("design"))

    def test_the_saved_facts_agree_with_the_catalog_and_the_table_is_current(self):
        catalog = load_catalog(ROOT / CATALOG)
        platforms = load_platforms(ROOT)
        self.assertTrue(platforms, "no saved facts under inventory/facts")
        source, behaviour = load_behaviour(ROOT)
        self.assertLessEqual(set(behaviour), set(catalog), "behaviour_groups.csv has a lock the catalog lacks")
        table = build_table(catalog, platforms, behaviour)
        metas = [meta for meta, _ in platforms]
        keys = [(f"{m['os']}-{m['arch']}", m["arch"]) for m in metas]
        self.assertEqual(checks(table, keys), [])
        unbuilt = sorted(set(catalog) - {row["name"] for row in table})
        self.assertEqual((ROOT / TABLE).read_text(), render_markdown(table, metas, unbuilt, source),
                         "inventory/LOCK_INVENTORY.md is stale: run python -m scripts inventory --table-only")


ARM64_TEXT = """\
/tmp/libutils.dylib:
(__TEXT,__text) section
__ZN4Demo4lockEm:
    1000:\tadrp\tx0, 67 ; 0x44000
    1004:\tadd\tx0, x0, #0xd0
    1008:\tldr\tx9, [x0]
    100c:\tblr\tx9
    1010:\tldaddal\tx9, x20, [x8]
    1014:\tyield
    1018:\tbl\t0x2f1a0 ; symbol stub for: _sched_yield
    101c:\tb\t__ZN4Demo6helperEv
__ZN4Demo6helperEv:
    1020:\tswpal\tx8, x19, [x9]
    1024:\tldr\tx21, [x21, #0x1e0] ; literal pool symbol address: __ZZN13SoftwareMutex22spin_delay_exponentialEvE8attempts
    1028:\tdmb\tish
    102c:\tret
"""
MACHO_SECTIONS = """\
Sections:
Idx Name             Size     VMA              Type
  0 __text           00001000 0000000000001000 TEXT
  9 __data           00000010 0000000000044000 DATA
 10 __thread_vars    00000108 0000000000044010 DATA
"""
MACHO_SYMBOLS = """\
00000000000440d0 l     O __DATA,__thread_vars __ZN4Demo4nodeE
0000000000044008  w    O __DATA,__data __ZZN13SoftwareMutex22spin_delay_exponentialEvE8attempts
0000000000000000      d  *UND* __ZZN13SoftwareMutex22spin_delay_exponentialEvE8attempts
"""

X86_MACHO_TEXT = """\
__ZN4Demo6unlockEm:
    2000:\tlock
    2001:\txaddq\t%r14, (%rax)
    2005:\tlock
    2006:\taddq\t$0x0, 0x80(%rsp)
    200c:\txchgb\t%al, (%rbx)
    200e:\txchgq\t%rax, %rbx
    2011:\tleaq\t__ZN4Demo4nodeE(%rip), %rdi ## Demo::node
    2018:\tcallq\t*(%rdi)
    201a:\tcallq\t*0x8(%rax)
    201d:\tpause
    201f:\tcallq\t0x3a14e ## symbol stub for: _malloc
    2024:\tjmp\t0x3a13c ## symbol stub for: __ZNSt3__120__libcpp_atomic_waitEPVKvx
"""

ELF_TEXT = """\
0000000000001000 <Demo::lock(unsigned long)>:
    1000:\tlock cmpxchg %rcx,(%rdx)
    1005:\tcall   1030 <sched_yield@plt>
    100a:\tcall   1100 <Demo::helper(int, int)>
    100f:\tmov    0x2fd8(%rip),%rax        # 4040 <Demo::tail>
    1016:\tmov    %fs:0xfffffffffffffff8,%rax
    101f:\tret

0000000000001100 <Demo::helper(int, int)>:
    1100:\tlock xadd %eax,(%rdx)
    1104:\tret
"""
ELF_SECTIONS = """\
Sections:
Idx Name          Size      VMA               LMA               File off  Algn
 12 .text         00000200  0000000000001000  0000000000001000  00001000  2**4
 23 .bss          00000010  0000000000004040  0000000000004040  00003040  2**3
"""
ELF_SYMBOLS = "0000000000004040 l     O .bss\t0000000000000008              Demo::tail\n"
ELF_TEMPLATE_PLT_TEXT = """\
0000000000001000 <Demo::lock(unsigned long)>:
    1000:\tcall   1200 <void std::__atomic_wait_address_bare<std::__atomic_semaphore::_M_acquire()::{lambda()#1}>(int const*)@plt>
    1005:\tjmp    1100 <YieldEvery<1024u>::pause()@plt>

0000000000001100 <YieldEvery<1024u>::pause()>:
    1100:\tcall   1200 <sched_yield@plt>
    1105:\tret

0000000000001180 <Guard::lock()>:
    1180:\tmov    %fs:0x28,%rax
    1188:\tret
"""


class DisassemblyTests(unittest.TestCase):
    def test_arm64_atomics_calls_and_thread_local_and_static_data(self):
        binary = parse_disassembly(ARM64_TEXT, MACHO_SECTIONS, MACHO_SYMBOLS, "arm64", macho=True)
        self.assertIn("Demo::lock(unsigned long)", binary.by_name)
        facts = analyse(binary, binary.by_name["Demo::lock(unsigned long)"])
        self.assertEqual(facts.rmw, {"fetch-add", "exchange"})  # helper reached by its named branch
        self.assertEqual((facts.fences, facts.hints, facts.functions), (1, {"yield"}, 2))
        self.assertEqual(facts.calls, {"yield": {"sched_yield"}})
        self.assertEqual(facts.indirect_calls, 0)  # the blr is the thread-local access
        self.assertEqual(facts.thread_local, {"Demo::node"})
        self.assertEqual(facts.static_data, {"SoftwareMutex::spin_delay_exponential()::attempts"})

    def test_x86_lock_prefix_fences_seq_cst_stores_and_indirect_calls(self):
        binary = parse_disassembly(X86_MACHO_TEXT, MACHO_SECTIONS, MACHO_SYMBOLS, "x86_64", macho=True)
        facts = analyse(binary, 0x2000)
        self.assertEqual(facts.rmw, {"fetch-add", "exchange"})  # xchg reg,reg is not atomic
        self.assertEqual((facts.fences, facts.hints), (1, {"pause"}))  # lock add $0,(%rsp) is a fence
        self.assertEqual(facts.indirect_calls, 1)
        self.assertEqual(facts.thread_local, {"Demo::node"})
        self.assertEqual(facts.calls["heap"], {"malloc"})
        self.assertIn("OS wait", facts.calls)

    def test_gnu_objdump_on_linux(self):
        binary = parse_disassembly(ELF_TEXT, ELF_SECTIONS, ELF_SYMBOLS, "x86_64", macho=False)
        facts = analyse(binary, 0x1000)
        self.assertEqual(facts.rmw, {"CAS", "fetch-add"})
        self.assertEqual(facts.calls, {"yield": {"sched_yield"}})
        self.assertEqual(facts.static_data, {"Demo::tail"})
        self.assertEqual(facts.thread_local, {"(thread-local access)"})
        self.assertEqual(facts.functions, 2)

    def test_linux_template_plt_calls_reach_waits_and_yields(self):
        binary = parse_disassembly(ELF_TEMPLATE_PLT_TEXT, ELF_SECTIONS, "", "x86_64", macho=False)
        facts = analyse(binary, 0x1000)
        self.assertIn("OS wait", facts.calls)
        self.assertEqual(facts.calls["yield"], {"sched_yield"})

    def test_linux_stack_guard_is_not_reported_as_lock_thread_local_state(self):
        binary = parse_disassembly(ELF_TEMPLATE_PLT_TEXT, ELF_SECTIONS, "", "x86_64", macho=False)
        facts = analyse(binary, 0x1180)
        self.assertEqual(facts.thread_local, set())


class TableTests(unittest.TestCase):
    def test_probe_output_keeps_the_null_lock_by_name(self):
        probe = parse_probe('# lock_inventory arch=arm64 compiler="clang 17"\n'
                            "name,status,class\nnull,ok,\"NullMutex\"\n")
        self.assertEqual((probe.arch, probe.compiler, probe.rows[0]["name"]), ("arm64", "clang 17", "null"))

    def test_a_designed_wait_the_binary_does_not_show_is_reported(self):
        catalog = {"x": {"family": "spin", "ordering": "unfair", "wait": "pure spin", "design": "d"}}
        facts = {"x": {"name": "x", "class": "X", "reported_name": "x", "waits": "yield",
                       "static_data": "X::state", "thread_local": "", "allocations_per_acquisition": "0"}}
        table = build_table(catalog, [({"os": "linux", "arch": "x86_64"}, facts)])
        found = checks(table, [("linux-x86_64", "x86-64")])
        self.assertEqual(len(found), 2)
        self.assertIn("designed to wait by *pure spin*, but its `lock()` reaches yield", found[0])
        self.assertIn("shared by every instance", found[1])

    def test_a_lock_newer_than_the_first_platforms_facts_is_described_from_another(self):
        catalog = {name: {"family": "ticket", "ordering": "FIFO", "wait": "spin then yield", "design": "d"}
                   for name in ("old", "new")}
        fact = lambda name, waits: {"name": name, "class": name.title(), "waits": waits, "static_data": "",
                                    "thread_local": "", "rmw_lock": "exchange"}
        linux, mac = {"old": fact("old", "yield")}, {n: fact(n, "yield") for n in ("old", "new")}
        table = build_table(catalog, [({"os": "linux", "arch": "x86_64"}, linux),
                                      ({"os": "darwin", "arch": "arm64"}, mac)])
        row = next(r for r in table if r["name"] == "new")
        self.assertEqual(row["class"], "New")
        self.assertFalse(is_rmw_free(row, "linux-x86_64"))     # unknown there, not free of them
        self.assertEqual(checks(table, [("linux-x86_64", "x86-64"), ("darwin-arm64", "arm64")]), [])

    def test_memory_growth(self):
        row = lambda b1, b8, b64: {"bytes_1": b1, "bytes_8": b8, "bytes_64": b64}
        self.assertEqual(growth(row(96, 96, 96)), "fixed")
        self.assertEqual(growth(row(100, 170, 730)), "linear")
        self.assertEqual(growth(row(100, 170, 20000)), "superlinear")


if __name__ == "__main__":
    unittest.main()
