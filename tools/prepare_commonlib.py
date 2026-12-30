# Copyright (c) 2026 Asciimov. SPDX-License-Identifier: GPL-3.0-or-later
"""Generate scoped CommonLib header overlays without changing the submodule."""

import argparse
from pathlib import Path
import re

EXPECTED = {"ImageSpaceEffect.h": 5, "PowerArmor.h": 1, "Utilities.h": 1, "Workshop.h": 3}
OVERLAY_SUFFIXES = {".h", ".hpp", ".inl"}


def require(condition, message):
    if not condition:
        raise SystemExit(f"prepare_commonlib.py: {message}")


def remove_stale(destination, generated):
    root = destination.resolve()
    keep = {(root / relative).resolve() for relative in generated}
    for path in sorted(root.rglob("*"), reverse=True):
        resolved = path.resolve()
        if not resolved.is_relative_to(root) or resolved == root:
            continue
        if path.is_file() and path.suffix.lower() in OVERLAY_SUFFIXES and resolved not in keep:
            path.unlink()
        elif path.is_dir() and not path.is_symlink() and not any(path.iterdir()):
            path.rmdir()


def generate(source, destination):
    source, destination = source.resolve(), destination.resolve()
    require(source.is_dir(), f"CommonLib include directory not found: {source}")
    require(
        destination != source and not destination.is_relative_to(source) and not source.is_relative_to(destination),
        f"overlay directory {destination} overlaps the CommonLib headers {source}",
    )
    pattern = re.compile(
        r"^(\t\t)(inline static|inline|static) REL::Relocation<(.+)>\s+(\w+)\{ (REL::(?:ID|RelocationID)\([^\n]+\)) \};$",
        re.M,
    )
    generated = []
    for name, count in EXPECTED.items():
        relative = Path("RE/Bethesda") / name
        text = (source / relative).read_text(encoding="utf-8")

        def lazy(match):
            indent, scope, kind, var_name, address = match.groups()
            scope = "static" if scope == "inline static" else "inline"
            return (
                f"{indent}[[nodiscard]] {scope} REL::Relocation<{kind}>& Get_{var_name}()\n"
                f"{indent}{{\n{indent}\tstatic REL::Relocation<{kind}> value{{ {address} }};\n"
                f"{indent}\treturn value;\n{indent}}}"
            )

        text, changed = pattern.subn(lazy, text)
        require(changed == count, f"{name} changed; re-audit its {count} eager globals (found {changed})")
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists() or target.read_text(encoding="utf-8") != text:
            target.write_text(text, encoding="utf-8")
        generated.append(relative)

    # Fix OG-only IDs and missing MemoryManager heap allocators/destructors in CommonLibF4 BSScript headers.
    # Without F4_HEAP_REDEFINE_NEW (and Stack::~Stack), BSTSmartPointer::Release() calls the plugin's CRT
    # operator delete on Fallout 4 MemoryManager-allocated objects, causing STATUS_HEAP_CORRUPTION (0xC0000374).
    bss_patches = [
        (
            Path("RE/Bethesda/BSScript/Stack.h"),
            [
                ("REL::ID(1429302)", "REL::RelocationID(1429302, 2314680)"),
                (
                    "\t\tstatic_assert(sizeof(Stack) == 0xA8);\n\t}\n}",
                    "\t\tstatic_assert(sizeof(Stack) == 0xA8);\n\t}\n\n"
                    "\ttemplate <>\n"
                    "\tstruct BSTSmartPointerIntrusiveRefCount<BSScript::Stack>\n"
                    "\t{\n"
                    "\tpublic:\n"
                    "\t\tstatic void Acquire(stl::not_null<BSScript::Stack*> a_ptr) { a_ptr->IncRef(); }\n\n"
                    "\t\tstatic void Release(stl::not_null<BSScript::Stack*> a_ptr)\n"
                    "\t\t{\n"
                    "\t\t\tif (a_ptr->DecRef() == 0) {\n"
                    "\t\t\t\tusing dtor_t = void (*)(BSScript::Stack*);\n"
                    "\t\t\t\tstatic REL::Relocation<dtor_t> dtor{ REL::RelocationID(1325300, 2314676) };\n"
                    "\t\t\t\tdtor(a_ptr);\n"
                    "\t\t\t\tRE::free(a_ptr);\n"
                    "\t\t\t}\n"
                    "\t\t}\n"
                    "\t};\n}",
                ),
            ],
        ),
        (
            Path("RE/Bethesda/BSScript/Object.h"),
            [
                ("REL::ID(541793)", "REL::RelocationID(541793, 2314437)"),
                ("//\t\t\tF4_HEAP_REDEFINE_NEW(Object);", "\t\t\tF4_HEAP_REDEFINE_NEW(Object);"),
            ],
        ),
        (
            Path("RE/Bethesda/BSScript/Array.h"),
            [
                ("\t\t\t~Array();", "\t\t\t~Array();\n\n\t\t\tF4_HEAP_REDEFINE_NEW(Array);"),
            ],
        ),
        (
            Path("RE/Bethesda/BSScript/Struct.h"),
            [
                ("\t\t\t~Struct();", "\t\t\t~Struct();\n\n\t\t\tF4_HEAP_REDEFINE_NEW(Struct);"),
            ],
        ),
        (
            Path("RE/Bethesda/BSScript/Internal/VirtualMachine.h"),
            [
                (
                    "\t\t\t\t\tstd::uint32_t stackID;      // 00\n"
                    "\t\t\t\t\tVariable      returnValue;  // 08\n"
                    "\t\t\t\t};",
                    "\t\t\t\t\tF4_HEAP_REDEFINE_NEW(PendingLatentReturn);\n\n"
                    "\t\t\t\t\tstd::uint32_t stackID;      // 00\n"
                    "\t\t\t\t\tVariable      returnValue;  // 08\n"
                    "\t\t\t\t};",
                ),
            ],
        ),
        (
            Path("RE/Bethesda/MemoryManager.h"),
            [
                (
                    "\t\t[[nodiscard]] static MemoryManager& GetSingleton()\n"
                    "\t\t{\n"
                    "\t\t\tusing func_t = decltype(&MemoryManager::GetSingleton);\n"
                    "\t\t\tconst REL::Relocation<func_t> func{ REL::RelocationID(343176, 2193197) };\n"
                    "\t\t\treturn func();\n"
                    "\t\t}",
                    "\t\t[[nodiscard]] static MemoryManager& GetSingleton()\n"
                    "\t\t{\n"
                    "\t\t\tif (REL::Module::get().version() >= REL::Version(1, 11, 0, 0)) {\n"
                    "\t\t\t\tstatic REL::Relocation<MemoryManager*> singleton{ REL::ID(4807654) };\n"
                    "\t\t\t\treturn *singleton;\n"
                    "\t\t\t}\n"
                    "\t\t\tusing func_t = decltype(&MemoryManager::GetSingleton);\n"
                    "\t\t\tstatic REL::Relocation<func_t> func{ REL::RelocationID(343176, 2193197) };\n"
                    "\t\t\treturn func();\n"
                    "\t\t}",
                ),
            ],
        ),
    ]
    for relative, replacements in bss_patches:
        text = (source / relative).read_text(encoding="utf-8")
        for old_s, new_s in replacements:
            require(old_s in text, f"{relative} changed; expected {old_s!r}")
            text = text.replace(old_s, new_s, 1)
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists() or target.read_text(encoding="utf-8") != text:
            target.write_text(text, encoding="utf-8")
        generated.append(relative)

    remove_stale(destination, generated)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("source", type=Path)
    p.add_argument("destination", type=Path)
    a = p.parse_args()
    generate(a.source, a.destination)
