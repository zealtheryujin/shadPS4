# SPDX-License-Identifier: GPL-2.0-or-later
"""Writes one jump stub per function exported by a system DLL: objdump, dll name, output, skipped."""
import re
import subprocess
import sys

objdump, dll, out, skipped = sys.argv[1], sys.argv[2], sys.argv[3], set(sys.argv[4:])
dump = subprocess.run([objdump, "-p", "C:\\Windows\\System32\\" + dll],
                      capture_output=True, text=True, check=True).stdout
table = dump[dump.index("[Ordinal/Name Pointer] Table"):]
names = sorted(set(re.findall(r"^\s*\[\s*\d+\] \+base\[\s*\d+\]\s+[0-9a-f]+ (\w+)\s*$", table, re.M)) - skipped)
assert len(names) > 10, len(names)

lines = ["    .text"]
for i, name in enumerate(names):
    lines += [f"    .globl {name}", f"{name}:", f"    movl ${i}, %eax",
              f"    jmp *stub_table+{i * 8}(%rip)"]
lines += ["""
resolve_stub:
    pushq %rcx
    pushq %rdx
    pushq %r8
    pushq %r9
    pushq %rax
    subq $96, %rsp
    movups %xmm0, 32(%rsp)
    movups %xmm1, 48(%rsp)
    movups %xmm2, 64(%rsp)
    movups %xmm3, 80(%rsp)
    movl %eax, %ecx
    call ResolveExport
    movq %rax, %r11
    movups 32(%rsp), %xmm0
    movups 48(%rsp), %xmm1
    movups 64(%rsp), %xmm2
    movups 80(%rsp), %xmm3
    addq $96, %rsp
    popq %rax
    popq %r9
    popq %r8
    popq %rdx
    popq %rcx
    leaq stub_table(%rip), %r10
    movl %eax, %eax
    movq %r11, (%r10,%rax,8)
    jmp *%r11
    .data
    .balign 8
stub_table:"""]
lines += ["    .quad resolve_stub"] * len(names)
lines += ["    .globl g_export_names", "g_export_names:"]
lines += [f"    .quad name_{i}" for i in range(len(names))]
lines += [f'name_{i}: .asciz "{n}"' for i, n in enumerate(names)]
lines += ['    .section .drectve,"yn"']
lines += [f'    .ascii " -export:{n}"' for n in names]
open(out, "w", newline="\n").write("\n".join(lines) + "\n")
print(len(names), "exports")
