"""Writes one recompiled function as C++."""

import re

from capstone import x86 as X

from . import codegen
from .codegen import ctx as C

# --x87-float: x87 registers held in a function's locals (fp1, fp2, ...) are float instead of double where every
# value they can hold is a float on the PC. Direct3D 9's CreateDevice without D3DCREATE_FPU_PRESERVE sets the x87
# precision control to single (src/lib/fpucontrol.cpp), so the PC rounds every FADD/FSUB/FMUL/FDIV/FSQRT result to 24
# bits; loads stay exact. A function keeps double when a load or operand can exceed a float: 64/80-bit memory
# operands of loads and arithmetic, fild / integer arithmetic of 32/64-bit integers, the transcendental constants
# and functions (not rounded by the precision control), or the caller's registers (read below the entry stack).
# Compares and stores are exact either way. Clang then emits single-precision VFP code (sub_7e83e0: 44 f64 ops and
# 22 conversions -> 44 f32 ops, 200 -> 180 instructions).
X87_FLOAT = False
_X87_WIDE = {'fldpi', 'fldl2e', 'fldl2t', 'fldlg2', 'fldln2', 'fbld', 'fsin', 'fcos', 'fsincos', 'fptan', 'fpatan',
             'f2xm1', 'fyl2x', 'fyl2xp1', 'fscale', 'fprem', 'fprem1', 'fxtract'}
_X87_INT = {'fild': 4, 'fiadd': 4, 'fisub': 4, 'fisubr': 4, 'fimul': 4, 'fidiv': 4, 'fidivr': 4}
_X87_LOAD = {'fld', 'fadd', 'fsub', 'fsubr', 'fmul', 'fdiv', 'fdivr'}
_CALLER_REGISTER = re.compile(r'cpu\.fpu\.regs\[(\(fpu_count - |fpu_count & 7\])')


def x87_float(fn, text):
    """Whether the function's x87 locals can be float (X87_FLOAT)."""
    if not X87_FLOAT or _CALLER_REGISTER.search(text):
        return False
    for ins in fn.instructions:
        m = getattr(ins, 'mnemonic', '')
        if not m.startswith('f'):
            continue
        if m in _X87_WIDE:
            return False
        limit = _X87_INT.get(m, 8 if m in _X87_LOAD else 0)
        if limit and any(op.type == X.X86_OP_MEM and op.size >= limit for op in getattr(ins, 'operands', ())):
            return False
    return True


def raw(module, fn, ins):
    """Comment text of an instruction: address, bytes, disassembly."""
    if not ins.size:
        return '%s %s' % (ins.__class__.__name__, ins.op_str)
    data = module.image.read(ins.address, ins.size)
    return '%08x  %s%s %s %s' % (ins.address, data.hex(), ' ' * max(1, 23 - ins.size * 2), ins.mnemonic, ins.op_str)


def function_body(module, fn, function_names):
    """Body lines of the function after its local declarations."""
    ctx = C.Ctx(fn, function_names, record=False)
    sub = fn.sub
    lines = []
    frame = getattr(fn, 'frame', None)
    expected = {}
    if frame is not None:
        for (i, key) in list(frame.sites) + list(frame.stack_sites):
            expected.setdefault(i, set()).add(key)
        for slot in sorted(frame.slots.values(), key=lambda s: s.name):
            if slot.entry_load:
                offset = 'esp + 0x%xu' % slot.k if slot.k >= 0 else 'esp - 0x%xu' % -slot.k
                lines.append('  %s = rc::load<%s>(%s);' % (slot.name, slot.ctype, offset))
    if sub.dynamic_labels:
        lines += ['  goto start;', 'dynamic_jump:', '  switch(cpu.ip)', '  {', 'start:']
    if fn.entry != 0:
        lines.append('    goto L_entry_0x%08x;' % fn.entry_address)
    fallthrough = False
    for i, ins in enumerate(fn.instructions):
        # Labels go before the first instruction at an address (an added jump shares its predecessor's address).
        first = fn.index_of[ins.address] == i
        if first and ins.address in fn.dynamic_targets:
            if fallthrough:
                lines.append('  [[fallthrough]];')
            lines.append('  case 0x%08x:' % ins.address)
        if first and ins.address in fn.static_targets:
            lines.append('L_0x%08x:' % ins.address)
        if fn.entry != 0 and i == fn.entry:
            lines.append('L_entry_0x%08x:' % ins.address)
        if first and ins.address in fn.thread_segments:
            lines += ['    app->unlockContext(cpu);', '    win32::Thread::sleep(0);', '    app->lockContext(cpu);']
        lines.append('    // %s' % raw(module, fn, ins))
        if fn.branch[i][0] == 'skip':
            lines.append('    // skipped')
            code = []
        else:
            ctx.begin(i)
            code = codegen.generate(ctx, ins)
            if ctx.used_slots != expected.get(i, set()):
                raise AssertionError('0x%x: promoted stack slot accesses %s, generated %s'
                                     % (ins.address, expected.get(i), ctx.used_slots))
            code = ctx.slot_checks + code
        lines += ['    ' + l for l in code]
        fallthrough = ins.mnemonic not in ('jmp', 'ret')
    last = fn.n - 1
    if fn.branch[last][0] not in ('ret',) and not (fn.branch[last][0] in ('label', 'tail', 'dyntail', 'switch')
                                                   and fn.instructions[last].mnemonic == 'jmp'):
        ctx.begin(last)
        ctx.fdepth = fn.fpu_exit_depth(last)
        lines += ['    ' + l for l in ctx.exit_sync('exit')]
    if sub.dynamic_labels:
        lines += ['  default:', '    x86::guestTrap(cpu.ip, "jump table target outside the function");', '  }']
    return lines


def declarations(fn, body):
    """Locals used by the body: flags (loaded when live on entry) and saved operands of lazy producers."""
    text = '\n'.join(body)
    used = set(re.findall(r'\b(f_[a-z]{2}|lz[a-z]+_[0-9a-f]+)\b', text))
    lines = []
    if fn.local_registers:
        words = set(re.findall(r'\b(e[a-d]x|e[sd]i|e[sb]p)\b', text))
        for r in C.REGS:
            if r in words:
                lines.append('  [[maybe_unused]] x86::reg32 %s = cpu.%s;' % (r, r))
    if re.search(r'\bfpu_count\b', text):
        lines.append('  const x86::reg32 fpu_count = cpu.fpu.count;')
    fp_type = 'float' if x87_float(fn, text) else 'x86::Float'
    for n in sorted(set(int(x) for x in re.findall(r'\bfp(\d+)\b', text))):
        lines.append('  [[maybe_unused]] %s fp%d = 0;' % (fp_type, n))
    entry = fn.entry_loads()
    lines += fn.audit_reload_lines(sum(C.FLAG_BIT[f] for f in entry if 'f_' + f in used), fn.entry_address)
    for f in C.CPU_FLAGS:
        name = 'f_' + f
        if name in used:
            value = 'cpu.flags.%s' % f if f in entry else 'false'
            lines.append('  bool %s = %s;' % (name, value))
    for type_, name in fn.lazy_locals():
        if name in used:
            lines.append('  %s %s = 0;' % (type_, name))
    frame = getattr(fn, 'frame', None)
    if frame is not None:
        for slot in sorted(frame.slots.values(), key=lambda s: s.name):
            lines.append('  [[maybe_unused]] %s %s = 0;' % (slot.ctype, slot.name))
    if re.search(r'\bsb\b', text):
        lines.append('  RC_STACK_BASE(sb);')
    if re.search(r'\besp0\b', text):
        lines.append('  const x86::reg32 esp0 = cpu.esp;')
    return lines


def write_entry(out, header, module, program, fn, name, qualifier, declare, app_type, function_names):
    """Declares and writes one guest function. With a native override the translated body becomes <name>_guest,
    and the entry calls native::<name> through RC_NATIVE (include/native.h)."""
    parameters = '(%s* app, x86::CPU& cpu)' % app_type
    header.write('%svoid %s%s;\n' % (declare, name, parameters))
    if fn.entry_address in program.native_overrides:
        header.write('%svoid %s_guest%s;\n' % (declare, name, parameters))
        out.write('namespace native { void %s(win32::WinApplication* app, x86::CPU& cpu); }\n' % name)
        out.write('void %s%s%s\n{\n    RC_NATIVE(0x%x, native::%s, %s_guest);\n}\n\n'
                  % (qualifier, name, parameters, fn.entry_address, name, name))
        name += '_guest'
    write_function(out, module, fn, 'void %s%s%s' % (qualifier, name, parameters), function_names)


def write_function(out, module, fn, signature, function_names):
    body = function_body(module, fn, function_names)
    out.write('%s\n{\n  RC_USE(cpu);\n  RC_USE(app);\n' % signature)
    for line in declarations(fn, body) + body:
        out.write(line + '\n')
    out.write('}\n\n')
