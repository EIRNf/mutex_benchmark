"""Exhaustive checks of small lock models under x86-TSO (store buffers).

Run: .venv/bin/python tests/models/tso_models.py [--slow]
tests/test_tso_models.py runs the quick ones.

Each thread is a Python generator that yields its memory operations:

    ("load", var)            -> receives the value
    ("store", var, value)    goes into the thread's FIFO store buffer
    ("fence",)               waits until its buffer is empty
    ("cs+",) / ("cs-",)      enters / leaves the critical section
    ("wait", var, test)      a load that blocks until test(value) is true
    ("waitany", vars, test)  the same on several variables, until one passes
    ("try", var)             fence, then take a flag in one step; -> success

A buffered store reaches memory at any later moment, but in order; a thread
reads its own buffered stores first. That is x86-TSO without the locked
instructions, which these software locks do not use ("try" stands for a whole
software try-lock). Every interleaving is explored, so for the given threads and
rounds the answer is exact:

    breach     two threads in the critical section
    stuck      no thread can take a step, and not all are finished; with
               `progress`, also any state from which the end is unreachable
               (a thread that scans forever still takes steps)

A `wait` is a state, not a loop, so a stuck state is a real deadlock or a lost
wakeup. StoreFence, AcquireFence and ReleaseFence order nothing on x86 beyond
what TSO gives, so models leave them out. They do matter on arm64, which
scripts/fence_check.sh covers by running.
"""

import sys


def explore(programs, memory, limit=20_000_000, progress=False):
    """`programs`: one callable per thread, returning a fresh generator.

    Generators cannot be copied, so a thread's state is the list of values it
    has received; it is replayed when its next operation is needed, once per
    distinct history.
    """
    cache = {}

    def operation(thread, history):
        key = (thread, history)
        if key not in cache:
            generator = programs[thread]()
            try:
                op = next(generator)
                for value in history:
                    op = generator.send(value)
            except StopIteration:
                op = None
            # A thread's future depends on its locals, not on how it got there.
            frame = generator.gi_frame
            cache[key] = (op, None if frame is None else
                          (frame.f_lasti, _locals(generator)))
        return cache[key]

    def _locals(generator):
        parts = []
        while generator is not None:
            frame = generator.gi_frame
            if frame is None:
                break
            parts.append((frame.f_lasti, tuple(sorted(
                (k, v) for k, v in frame.f_locals.items()
                if isinstance(v, (int, bool, str, tuple))))))
            generator = generator.gi_yieldfrom
        return tuple(parts)

    names = tuple(sorted(memory))
    index = {name: i for i, name in enumerate(names)}
    start = (tuple(memory[name] for name in names),
             tuple(() for _ in programs),            # store buffers
             tuple(() for _ in programs),            # received values
             frozenset())                            # in the critical section
    stack, seen = [(start, None)], set()
    parents, finals = {}, []                         # only with `progress`
    while stack:
        (mem, buffers, histories, inside), parent = stack.pop()
        ops = [operation(t, histories[t]) for t in range(len(programs))]
        key = (mem, buffers, tuple(o[1] if o[0] is not None else None for o in ops), inside)
        if progress:
            parents.setdefault(key, []).append(parent)
        if key in seen:
            continue
        seen.add(key)
        if len(seen) > limit:
            raise RuntimeError(f"more than {limit} states")
        if len(inside) > 1:
            return "breach", len(seen)
        moved = False

        def push(mem, buffers, thread, value, inside):
            stack.append(((mem, buffers, histories[:thread] + (histories[thread] + (value,),)
                           + histories[thread + 1:], inside), key if progress else None))

        for t, (op, _) in enumerate(ops):
            if buffers[t]:                           # the oldest store reaches memory
                (slot, value), rest = buffers[t][0], buffers[t][1:]
                stack.append(((mem[:slot] + (value,) + mem[slot + 1:],
                               buffers[:t] + (rest,) + buffers[t + 1:], histories, inside),
                              key if progress else None))
                moved = True
            if op is None:
                continue
            kind = op[0]
            if kind in ("load", "wait"):
                slot = index[op[1]]
                value = next((v for s, v in reversed(buffers[t]) if s == slot), mem[slot])
                if kind == "wait" and not op[2](value):
                    continue
                push(mem, buffers, t, value, inside)
            elif kind == "waitany":
                slots = [index[name] for name in op[1]]
                if not any(op[2](next((v for s, v in reversed(buffers[t]) if s == slot), mem[slot]))
                           for slot in slots):
                    continue
                push(mem, buffers, t, None, inside)
            elif kind == "try":
                if buffers[t]:
                    continue
                slot = index[op[1]]
                push(mem[:slot] + (1,) + mem[slot + 1:], buffers, t, mem[slot] == 0, inside)
            elif kind == "store":
                added = buffers[t] + ((index[op[1]], op[2]),)
                push(mem, buffers[:t] + (added,) + buffers[t + 1:], t, None, inside)
            elif kind == "fence":
                if buffers[t]:
                    continue
                push(mem, buffers, t, None, inside)
            elif kind == "cs+":
                push(mem, buffers, t, None, inside | {t})
            elif kind == "cs-":
                push(mem, buffers, t, None, inside - {t})
            else:
                raise ValueError(op)
            moved = True
        if not moved:
            if any(op is not None for op, _ in ops):
                return "stuck", len(seen)
            finals.append(key)
    if progress:
        reached, todo = set(finals), list(finals)
        while todo:
            for parent in parents[todo.pop()]:
                if parent is not None and parent not in reached:
                    reached.add(parent)
                    todo.append(parent)
        if len(reached) != len(seen):
            return "stuck", len(seen)
    return "ok", len(seen)


def rounds(lock, unlock, count, **keys):
    def program():
        for _ in range(count):
            yield from lock(**keys)
            yield ("cs+",)
            yield ("cs-",)
            yield from unlock(**keys)
    return program


# ─── yang+fences: the Yang-Anderson tree ─────────────────────────────────────
# `fences`: which full fences are kept. The variant keeps "announce" (after
# spinner = 0), "acknowledge" (after rival's spinner = 1) and "exit" (after
# competitors = -1).

def yang(threads, count, fences=("announce", "acknowledge", "exit")):
    def path(me):                        # (node, side) from the leaf to the root
        steps, first, size = [], 0, threads
        while size > 1:
            side = 0 if me < first + size // 2 else 1
            steps.append((f"{first}/{size}", side))
            first, size = (first, size // 2) if side == 0 else (first + size // 2, size - size // 2)
        return steps[::-1]

    def level_lock(node, side, me):
        yield ("store", f"c{side}@{node}", me)
        yield ("store", f"t@{node}", me)
        yield ("store", f"s{me}@{node}", 0)
        if "announce" in fences:
            yield ("fence",)
        rival = yield ("load", f"c{1 - side}@{node}")
        if rival != -1:
            turn = yield ("load", f"t@{node}")
            if turn == me:
                theirs = yield ("load", f"s{rival}@{node}")
                if theirs == 0:
                    yield ("store", f"s{rival}@{node}", 1)
                    if "acknowledge" in fences:
                        yield ("fence",)
                yield ("wait", f"s{me}@{node}", lambda v: v != 0)
                turn = yield ("load", f"t@{node}")
                if turn == me:
                    yield ("wait", f"s{me}@{node}", lambda v: v == 2)

    def lock(me):
        for node, side in path(me):
            yield from level_lock(node, side, me)

    def unlock(me):
        for node, side in reversed(path(me)):
            yield ("store", f"c{side}@{node}", -1)
            if "exit" in fences:
                yield ("fence",)
            rival = yield ("load", f"t@{node}")
            if rival != me:
                yield ("store", f"s{rival}@{node}", 2)

    memory = {}
    for me in range(threads):
        for node, side in path(me):
            memory.update({f"c{side}@{node}": -1, f"c{1 - side}@{node}": -1,
                           f"t@{node}": -1, f"s{me}@{node}": 0})
    return explore([rounds(lock, unlock, count, me=me) for me in range(threads)], memory)


# ─── szymanski, and szymanski+2to4 ───────────────────────────────────────────

def szymanski(threads, count, skip_three, fenced=True):
    others = lambda me: [j for j in range(threads) if j != me]

    def lock(me):
        def put(value):
            yield ("store", f"f{me}", value)
            if fenced:
                yield ("fence",)
        yield from put(1)
        for j in others(me):
            yield ("wait", f"f{j}", lambda v: v < 3)
        yield from put(3)
        waiting = False
        for j in others(me):
            flag = yield ("load", f"f{j}")
            if flag == 1:
                waiting = True
                break
        if waiting:
            yield from put(2)
            # The waiting room: scan until somebody shows 4. Blocking on the
            # sum of the flags would hide the scan, so it is a loop of loads.
            door = False
            while not door:
                for j in others(me):
                    flag = yield ("load", f"f{j}")
                    if flag == 4:
                        door = True
                        break
            if not skip_three:
                yield from put(3)
        yield from put(4)
        for j in range(me):
            yield ("wait", f"f{j}", lambda v: v < 2)

    def unlock(me):
        for j in range(me + 1, threads):
            yield ("wait", f"f{j}", lambda v: v not in (2, 3))
        yield ("store", f"f{me}", 0)

    return explore([rounds(lock, unlock, count, me=me) for me in range(threads)],
                   {f"f{i}": 0 for i in range(threads)}, progress=True)


# ─── The linear elevator's exit ──────────────────────────────────────────────
# A thread announces itself (w), then tries the waker lock. The leader waits for
# its grant (g) or the free flag; everybody else waits for a grant. The waker
# lock is one flag taken in one step, and released by a plain store, as the
# Burns-Lamport and Lamport wakers do. The question is the exit: without a full
# fence, the waker lock's release and the own `w = 0` can still be in the store
# buffer while the scan finds nobody. A thread arriving then finds the waker
# lock taken, waits for a grant, and no leader is left to notice the free flag.
# The next arrival would save it; the last one is lost.

def elevator(threads, count, exit_fence=True):
    def lock(me):
        yield ("store", f"w{me}", 1)
        leader = yield ("try", "waker")
        if leader:
            yield ("waitany", (f"g{me}", "free"), lambda v: v == 1)
            yield ("store", "free", 0)
            yield ("store", "waker", 0)
        else:
            yield ("wait", f"g{me}", lambda v: v == 1)
        yield ("store", f"g{me}", 0)

    def unlock(me):
        yield ("store", f"w{me}", 0)
        if exit_fence:
            yield ("fence",)
        for offset in range(1, threads):
            waiting = yield ("load", f"w{(me + offset) % threads}")
            if waiting == 1:
                yield ("store", f"g{(me + offset) % threads}", 1)
                return
        yield ("store", "free", 1)

    memory = {"waker": 0, "free": 1}
    for i in range(threads):
        memory.update({f"w{i}": 0, f"g{i}": 0})
    return explore([rounds(lock, unlock, count, me=me) for me in range(threads)], memory)


# name: (model, expected); "bad" is a breach or a stuck state, whichever the
# search meets first.
MODELS = {
    "yang+fences, 2 threads x 3": (lambda: yang(2, 3), "ok"),
    "yang+onefence, 2 threads x 3": (lambda: yang(2, 3, ("announce", "exit")), "ok"),
    "yang without the announce fence": (lambda: yang(2, 2, ("acknowledge", "exit")), "bad"),
    "yang without the exit fence": (lambda: yang(2, 3, ("announce", "acknowledge")), "bad"),
    "szymanski, 2 threads x 2": (lambda: szymanski(2, 2, False), "ok"),
    "szymanski, 3 threads x 1": (lambda: szymanski(3, 1, False), "ok"),
    "szymanski+2to4, 2 threads x 2": (lambda: szymanski(2, 2, True), "ok"),
    "szymanski+2to4, 3 threads x 1": (lambda: szymanski(3, 1, True), "ok"),
    "szymanski+2to4 without fences": (lambda: szymanski(2, 1, True, fenced=False), "bad"),
    "linear elevator, 2 threads x 3": (lambda: elevator(2, 3), "ok"),
    "linear elevator, 3 threads x 2": (lambda: elevator(3, 2), "ok"),
    "linear elevator without the exit fence": (lambda: elevator(2, 2, exit_fence=False), "bad"),
}
# Minutes and gigabytes: not in the unit tests.
SLOW_MODELS = {
    "yang+fences, 3 threads x 2": (lambda: yang(3, 2), "ok"),
    "yang+onefence, 3 threads x 2": (lambda: yang(3, 2, ("announce", "exit")), "ok"),
}


def run(models):
    """Names whose result is not the expected one."""
    wrong = []
    for name, (model, expected) in models.items():
        result, states = model()
        if (result == "ok") != (expected == "ok"):
            wrong.append(name)
        print(f"{name:42s} {result:7s} {states:9d} states{'   WRONG' if name in wrong else ''}", flush=True)
    return wrong


if __name__ == "__main__":
    sys.exit(1 if run(MODELS | (SLOW_MODELS if "--slow" in sys.argv else {})) else 0)
