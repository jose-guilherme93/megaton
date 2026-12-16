#!/usr/bin/env python3
"""Dead-flag elimination for the lifted code (Phase 1 of the performance plan, docs/PORT_STATE.md).

Every `add/sub/and/or/xor/test` in the lifted code computes all five x86 flags through ADDF/SUBF/LOGICF, even when
nothing reads them before they are overwritten. This pass tracks, per function, which flags can still be read on some
path after each instruction (a backward liveness over the lifted control flow) and rewrites the macro to ADDF_M /
SUBF_M / LOGICF_M with only those flags requested (the _M variants are in port/runtime/fnv_lift_ops.h; with a literal
mask the unused computations fold away in the compiler).

Flow handled: fallthrough, labels, `if (<flags>) goto L_x;`, unconditional `goto L_x;`, calls (flags are not stored
across them: fnv_recomp.h FnvLocal::out_call, proven for the whole exe by tools/flags_scan.py), returns (flags dead)
and tail jumps RJMP/TAILCALL (flags kept: all live). Function entry is all-live, conservative.

What it deliberately leaves alone (safer, still correct):
  - lines with more than one flag macro, or inside a loop body (e.g. rep movs/stos)
  - inc/dec, which save and restore CF around ADDF/SUBF
  - lines that both read and write the same flag (a macro's result feeding its own condition)

usage: python3 tools/flag_liveness.py out/recomp/recomp_*.cpp     (report only, no write)
       python3 tools/flag_liveness.py --selftest
       (tools/recomp.py --flag-liveness runs it on every shard before writing)
"""
import re
import sys

FLAGS = ('zf', 'sf', 'cf', 'of', 'pf')
BIT = {f: 1 << i for i, f in enumerate(FLAGS)}      # zf 1, sf 2, cf 4, of 8, pf 16
ALL = 31
ALL_SET = set(FLAGS)

LABEL = re.compile(r'^L_([0-9a-f]{8}):$')
IF_GOTO = re.compile(r'^\s*if \(.*\) goto (L_[0-9a-f]{8});')
GOTO = re.compile(r'\bgoto (L_[0-9a-f]{8});')
RET = re.compile(r'\b(RETURN\(\d+\)|return;)')
TAIL = re.compile(r'\b(RJMP|TAILCALL)\(')
CALL = re.compile(r'\b(RCALL|RCALLI|RCALLK|RCALLIK)\(')
FLAGREF = re.compile(r'\bs\.(zf|sf|cf|of|pf)\b')
MACRO = re.compile(r'\b(ADDF|SUBF|LOGICF)\(')
INC_DEC = re.compile(r's\.cf = cf_')
COMMENT = re.compile(r'\s*//.*$')


def strip_comment(line):
    return COMMENT.sub('', line)


ASSIGN = re.compile(r'\bs\.(zf|sf|cf|of|pf)\s*=\s*([^;]*);')


def line_effects(code):
    """(flags read, flags written) by one line of lifted code. An assignment to s.<flag> is a write, not a read; a
    flag named on its right-hand side (cmc's s.cf = !s.cf) is a read."""
    writes = set()
    reads = set()
    rest = []
    last = 0
    for m in ASSIGN.finditer(code):
        writes.add(m.group(1))
        reads |= set(FLAGREF.findall(m.group(2)))
        rest.append(code[last:m.start()])
        last = m.end()
    rest.append(code[last:])
    reads |= set(FLAGREF.findall(''.join(rest)))
    if 'SAHF(' in code:
        writes |= {'zf', 'sf', 'pf', 'cf'}
    if re.search(r'\bpopf(d)?\b', code):
        writes |= ALL_SET
    m = MACRO.search(code)
    if m:
        # ADDF/SUBF/LOGICF write all five, but only when they certainly run: inside an if/while of the same line (a
        # shift by a variable count, a rep string op) the write is conditional and must not kill the old value.
        cond = re.search(r'\b(if|while) \(', code[:m.start()])
        if not cond:
            writes |= ALL_SET
    return reads, writes


def split_lines(body):
    return body.split('\n')


def analyze(lines):
    """Per line: (reads, writes, successors, live_in, live_out). Successors are line indices."""
    n = len(lines)
    labels = {}
    for i, l in enumerate(lines):
        m = LABEL.match(l.strip())
        if m:
            labels['L_' + m.group(1)] = i
    reads, writes, succ, tail = [], [], [], []
    for i, l in enumerate(lines):
        code = strip_comment(l)
        r, w = line_effects(code)
        reads.append(r)
        writes.append(w)
        st = code.strip()
        s = []
        t = False
        ret_m, tail_m = RET.search(st), TAIL.search(st)
        # a return/tail jump guarded by an if of the same line still has a fallthrough path
        cond_ret = ret_m and re.search(r'\bif \(', st[:ret_m.start()])
        cond_tail = tail_m and re.search(r'\bif \(', st[:tail_m.start()])
        if LABEL.match(st):
            if i + 1 < n:
                s = [i + 1]
        elif IF_GOTO.match(st):
            s = [i + 1] if i + 1 < n else []
            tgt = IF_GOTO.match(st).group(1)
            if tgt in labels:
                s.append(labels[tgt])
        elif GOTO.search(st):
            tgt = GOTO.search(st).group(1)
            s = [labels[tgt]] if tgt in labels else []
        elif ret_m and not cond_ret:
            s = []
        elif tail_m:
            t = True                               # flags are kept by the tail jump
            s = [i + 1] if (cond_tail and i + 1 < n) else []
        else:
            s = [i + 1] if i + 1 < n else []
        succ.append(s)
        tail.append(t)
    live_in = [set() for _ in range(n)]
    live_out = [set() for _ in range(n)]
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            out = set(ALL_SET) if tail[i] else set()
            for j in succ[i]:
                out |= live_in[j]
            inn = reads[i] | (out - writes[i])
            if out != live_out[i] or inn != live_in[i]:
                live_out[i], live_in[i] = out, inn
                changed = True
    return reads, writes, succ, live_in, live_out


def insert_mask(line, macro, mask):
    """`... ADDF(args); ...` -> `... ADDF_M(args, 5u); ...` (the first occurrence, balanced parentheses)."""
    at = line.find(macro + '(')
    if at < 0:
        return line
    open_at = at + len(macro)
    depth = 0
    for k in range(open_at, len(line)):
        if line[k] == '(':
            depth += 1
        elif line[k] == ')':
            depth -= 1
            if depth == 0:
                return line[:at] + macro + '_M' + line[open_at:k] + ', %du' % mask + line[k:]
    return line


def rewrite_function(body):
    """Rewrites one lifted function's text. Returns (new text, macros rewritten, masks {flag set: count})."""
    lines = split_lines(body)
    labels = {l.strip()[2:-1] for l in lines if LABEL.match(l.strip())}
    for l in lines:                                # a jump I cannot follow means a control flow I do not understand
        for tgt in re.findall(r'goto (L_[0-9a-f]{8});', l):
            if tgt[2:] not in labels:
                return body, 0, {}
    reads, writes, succ, live_in, live_out = analyze(lines)
    out = list(lines)
    done = 0
    masks = {}
    for i, l in enumerate(lines):
        code = strip_comment(l)
        macros = MACRO.findall(code)
        if len(macros) != 1 or INC_DEC.search(code):
            continue
        need = reads[i] | live_out[i]
        if need == ALL_SET or (need & ALL_SET) != need:
            continue
        mask = sum(BIT[f] for f in need)
        out[i] = insert_mask(l, macros[0], mask)
        done += 1
        key = ''.join(f for f in FLAGS if f in need) or '-'
        masks[key] = masks.get(key, 0) + 1
    return '\n'.join(out), done, masks


FUNC = re.compile(r'^(?:static inline )?void (?:f|fl)_([0-9a-f]{8})\(FnvCpu& s_?\)\n\{', re.M)
# The statically linked MSVC CRT plus the compiler-generated initializers: hand-written assembly (exception
# unwinding, setjmp/longjmp, thread start, all the 64-bit helpers) that does not follow the conventions the analysis
# assumes. tools/recomp.py's callee_saved_pass skips the same range for the same reason. Not optimizing it costs little.
CRT = (0x00bff000, 0x00d9b000)


def rewrite_text(text, crt=CRT):
    """Rewrites every lifted function body in a shard. Returns (new text, functions touched, macros, masks)."""
    starts = [m.start() for m in FUNC.finditer(text)] + [len(text)]
    parts = [text[:starts[0]]]
    nf = nm = skipped = 0
    masks = {}
    for a, b in zip(starts, starts[1:]):
        m = FUNC.match(text, a)
        addr = int(m.group(1), 16) if m else 0
        if crt and crt[0] <= addr < crt[1]:
            parts.append(text[a:b])
            skipped += 1
            continue
        new, n, mk = rewrite_function(text[a:b])
        parts.append(new)
        if n:
            nf += 1
            nm += n
            for k, v in mk.items():
                masks[k] = masks.get(k, 0) + v
    return ''.join(parts), nf, nm, masks


SELFTEST = r'''
void f_00000001(FnvCpu& s_)
{
    { uint32_t a_ = s.eax, b_ = 0x4u, r_ = a_ + b_; ADDF(a_, b_, r_, 32); s.eax = (uint32_t)(r_); }  // 00000001 add eax, 4
    { uint32_t r_ = (0x1u) & (0x2u); LOGICF(r_, 32); s.zf = 0; }  // 00000002 and 1, 2 (zf overwritten: dead)
    if (s.zf) goto L_00000010;  // 00000003 je
    RETURN(0);
L_00000010:
    { uint32_t a_ = s.eax, b_ = 0x1u, r_ = a_ - b_; SUBF(a_, b_, r_, 32); s.cf = 0; }  // 00000010 sub eax, 1 (cf overwritten: dead)
    if (s.zf) goto L_00000010;  // 00000011 je (loops: zf live before both)
    { uint32_t a_ = s.eax, c_ = s.ecx & 31u; if (c_) { uint32_t r_ = a_ << c_; LOGICF(r_, 32); s.eax = r_; } }  // 00000012 shl eax, cl (conditional write)
    if (s.cf) goto L_00000010;  // 00000013 jb (cf must still be live before the shift: it may not run)
    RETURN(0);
}
'''


def selftest():
    body = SELFTEST.strip('\n')
    new, n, masks = rewrite_function(body)
    ok = True
    # the add: its flags are never read before being overwritten by the next LOGICF -> mask 0
    # the and: zf is read by the je -> 1
    # the sub at the loop head: zf by the je, and cf because the conditional shift may not run before the jb
    #   (a conditional write must not kill the old value: with that bug this would be 1)
    # the shift: only cf is read after it -> 4
    for want in ('ADDF_M(a_, b_, r_, 32, 0u)', 'LOGICF_M(r_, 32, 1u)', 'SUBF_M(a_, b_, r_, 32, 5u)',
                 'LOGICF_M(r_, 32, 4u)'):
        if want not in new:
            print('FAIL missing: %s' % want)
            ok = False
    if 'ADDF_M(a_, b_, r_, 32, 31u)' in new or 'SUBF_M(a_, b_, r_, 32, 1u)' in new:
        print('FAIL over-conservative or unsound')
        ok = False
    print('selftest: %s (%d macros rewritten, masks %s)' % ('ok' if ok else 'FAILED', n, masks))
    return 0 if ok else 1


def main():
    args = [a for a in sys.argv[1:]]
    if not args or args[0] == '--selftest':
        return selftest()
    write = '--write' in args
    args = [a for a in args if a != '--write']
    tot = files = 0
    for p in args:
        text = open(p, errors='replace').read()
        new, nf, nm, masks = rewrite_text(text)
        files += 1
        tot += nm
        if nm:
            print('%-40s %4d functions %6d macros %s' % (p, nf, nm, masks))
        if write and new != text:
            with open(p, 'w') as f:
                f.write(new)
    print('%d files, %d macros rewritable%s' % (files, tot, ' (written)' if write else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main())
