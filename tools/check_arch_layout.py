#!/usr/bin/env python3
"""Check include hygiene, module structure, and layer rules in kernel/arch/aarch64,
kernel/arch/x86, kernel/interrupts, and kernel/include/interrupts."""

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys


SOURCE_EXTENSIONS = {".c", ".S", ".s"}
SCAN_EXTENSIONS = {".c", ".h", ".S", ".s", ".inc"}
CMAKE_SOURCE_EXTENSIONS = (".c", ".S", ".s", ".asm")
SOURCE_LIST_COMMANDS = {
    "add_arm64_module",
    "add_x86_module",
    "add_kernel_library",
    "target_sources",
    "set",
    "list",
}

INCLUDE_PATTERN = re.compile(r'^[ \t]*#[ \t]*include[ \t]+"([^"]+)"', re.MULTILINE)
ANGLE_INCLUDE_PATTERN = re.compile(r'^[ \t]*#[ \t]*include[ \t]*<([^>]+)>', re.MULTILINE)


@dataclass(frozen=True)
class Violation:
    """Single layout rule violation for sorted reporting."""

    category: str
    path: str
    line: int
    message: str

    def format(self) -> str:
        return f"{self.category}: {self.path}:{self.line}: {self.message}"


@dataclass
class ModuleInfo:
    """Parsed metadata for one add_arm64_module() or add_x86_module() target."""

    name: str
    layer: int
    shared: bool
    directory: Path
    cmake_rel: str
    line: int
    depends: list[tuple[str, int]]


def strip_c_comments(text: str) -> str:
    """Remove C block and line comments while keeping line numbers unchanged."""
    out: list[str] = []
    i = 0
    n = len(text)
    in_string = False
    in_char = False
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if in_string:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == '"':
                in_string = False
            i += 1
            continue
        if in_char:
            out.append(ch)
            if ch == "\\" and i + 1 < n:
                out.append(nxt)
                i += 2
                continue
            if ch == "'":
                in_char = False
            i += 1
            continue
        if ch == '"':
            in_string = True
            out.append(ch)
            i += 1
        elif ch == "'":
            in_char = True
            out.append(ch)
            i += 1
        elif ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    out.append("  ")
                    i += 2
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
        elif ch == "/" and nxt == "/":
            i += 2
            while i < n and text[i] != "\n":
                i += 1
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def parse_cmake_commands(text: str) -> list[tuple[str, int, list[tuple[str, int]]]]:
    """Parse CMake commands into (command_lower, start_line, [(arg, arg_line), ...])."""
    commands: list[tuple[str, int, list[tuple[str, int]]]] = []
    i = 0
    n = len(text)
    line = 1

    def skip_ws_and_comments() -> None:
        nonlocal i, line
        while i < n:
            ch = text[i]
            if ch in " \t\r":
                i += 1
            elif ch == "\n":
                line += 1
                i += 1
            elif ch == "#":
                if text[i : i + 3] == "#[[":
                    i += 3
                    while i < n:
                        if text[i : i + 2] == "]]":
                            i += 2
                            break
                        if text[i] == "\n":
                            line += 1
                        i += 1
                else:
                    while i < n and text[i] != "\n":
                        i += 1
            else:
                break

    while i < n:
        skip_ws_and_comments()
        if i >= n:
            break
        cmd_start = i
        cmd_line = line
        while i < n and (text[i].isalnum() or text[i] in "_-"):
            i += 1
        cmd_name = text[cmd_start:i].lower()
        skip_ws_and_comments()
        if not cmd_name or i >= n or text[i] != "(":
            # Advance past unexpected characters so malformed lines do not loop.
            if i < n:
                if text[i] == "\n":
                    line += 1
                i += 1
            continue

        i += 1  # consume '('
        depth = 1
        args: list[tuple[str, int]] = []
        while i < n and depth > 0:
            skip_ws_and_comments()
            if i >= n:
                break
            ch = text[i]
            if ch == ")":
                depth -= 1
                i += 1
                if depth == 0:
                    break
                continue
            if ch == "(":
                depth += 1
                i += 1
                continue
            arg_line = line
            if ch == '"':
                i += 1
                buf: list[str] = []
                while i < n:
                    c = text[i]
                    if c == "\\" and i + 1 < n:
                        buf.append(text[i + 1])
                        if text[i + 1] == "\n":
                            line += 1
                        i += 2
                        continue
                    if c == '"':
                        i += 1
                        break
                    if c == "\n":
                        line += 1
                    buf.append(c)
                    i += 1
                args.append(("".join(buf), arg_line))
            else:
                buf = []
                while i < n:
                    c = text[i]
                    if c in " \t\r\n()#\"":
                        break
                    buf.append(c)
                    i += 1
                if buf:
                    args.append(("".join(buf), arg_line))
        commands.append((cmd_name, cmd_line, args))
    return commands


def check_quoted_includes(arch_dir: Path, root: Path) -> list[Violation]:
    """Check that quoted includes never contain '/' or '..'."""
    violations: list[Violation] = []
    for path in sorted(arch_dir.rglob("*")):
        if not path.is_file() or path.suffix not in SCAN_EXTENSIONS:
            continue
        rel = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        cleaned = strip_c_comments(text)
        for match in INCLUDE_PATTERN.finditer(cleaned):
            target = match.group(1)
            if "/" in target or ".." in target:
                line = cleaned.count("\n", 0, match.start()) + 1
                violations.append(
                    Violation(
                        "quoted-include",
                        rel,
                        line,
                        f'quoted include "{target}" must not contain "/" or ".."',
                    )
                )
    return violations


def check_directories_and_public_headers(
    arch_dir: Path,
    root: Path,
    header_namespace: str = "arm64",
) -> list[Violation]:
    """Check source directories for CMakeLists.txt and validate <header_namespace/...> headers."""
    violations: list[Violation] = []
    exported_headers: dict[str, list[tuple[str, str]]] = {}

    for directory in sorted([arch_dir, *(p for p in arch_dir.rglob("*") if p.is_dir())]):
        rel_dir = directory.relative_to(root).as_posix()
        is_under_include = "include" in directory.relative_to(arch_dir).parts

        direct_sources = [
            child
            for child in directory.iterdir()
            if child.is_file() and child.suffix in SOURCE_EXTENSIONS
        ]
        if direct_sources:
            if is_under_include:
                for src in sorted(direct_sources):
                    violations.append(
                        Violation(
                            "source-in-include",
                            src.relative_to(root).as_posix(),
                            1,
                            "source file must not live under an include directory",
                        )
                    )
            elif not (directory / "CMakeLists.txt").is_file():
                violations.append(
                    Violation(
                        "missing-cmakelists",
                        rel_dir,
                        1,
                        "directory contains source files but has no CMakeLists.txt",
                    )
                )

        if directory.name == "include" and directory != arch_dir:
            module_rel = directory.parent.relative_to(root).as_posix()
            for item in sorted(directory.rglob("*")):
                if not item.is_file():
                    continue
                item_rel = item.relative_to(root).as_posix()
                sub = item.relative_to(directory)
                parts = sub.parts
                if len(parts) != 2 or parts[0] != header_namespace or item.suffix not in {".h", ".inc"}:
                    violations.append(
                        Violation(
                            "public-header-layout",
                            item_rel,
                            1,
                            f"public headers must live directly at <module>/include/{header_namespace}/<name>.h",
                        )
                    )
                else:
                    exported_headers.setdefault(parts[1], []).append((module_rel, item_rel))

    for header_name, providers in sorted(exported_headers.items()):
        if len(providers) > 1:
            locs = ", ".join(mod for mod, _ in providers)
            for _, item_rel in providers:
                violations.append(
                    Violation(
                        "duplicate-public-header",
                        item_rel,
                        1,
                        f"header <{header_namespace}/{header_name}> is exported by multiple modules ({locs})",
                    )
                )
    return violations


def check_kernel_include_arch_targets(root: Path) -> list[Violation]:
    """Ensure kernel/include/arch/x86 and kernel/include/arch/aarch64 contain only arch.h."""
    violations: list[Violation] = []
    for target in ("x86", "aarch64"):
        inc_dir = root / "kernel/include/arch" / target
        if not inc_dir.is_dir():
            continue
        for item in sorted(inc_dir.rglob("*")):
            if not item.is_file():
                continue
            rel = item.relative_to(inc_dir).as_posix()
            if rel != "arch.h":
                violations.append(
                    Violation(
                        "leaked-kernel-header",
                        item.relative_to(root).as_posix(),
                        1,
                        f"only arch.h may live in kernel/include/arch/{target}; move internal headers into their {target} module",
                    )
                )
    return violations


ARCH_DECL_PATTERN = re.compile(
    r"^[ \t]*(KERNELAPI|__EXTERN)\b[^;()]*?\b([A-Za-z_][A-Za-z0-9_]*)[ \t]*\(",
    re.MULTILINE,
)


def check_kernel_include_arch_symbols(root: Path) -> list[Violation]:
    """Ensure public arch-glue headers declare only KERNELAPI/KERNELABI Arch* functions."""
    inc_dir = root / "kernel/include/arch"
    if not inc_dir.is_dir():
        return []
    violations: list[Violation] = []
    for item in sorted(inc_dir.glob("*.h")):
        if not item.is_file():
            continue
        rel = item.relative_to(root).as_posix()
        cleaned = strip_c_comments(item.read_text(encoding="utf-8", errors="replace"))
        for match in ARCH_DECL_PATTERN.finditer(cleaned):
            macro = match.group(1)
            name = match.group(2)
            line = cleaned.count("\n", 0, match.start()) + 1
            if macro != "KERNELAPI":
                violations.append(
                    Violation(
                        "arch-glue-linkage",
                        rel,
                        line,
                        f"{name} must use KERNELAPI ... KERNELABI instead of {macro}",
                    )
                )
            if not name.startswith("Arch"):
                violations.append(
                    Violation(
                        "arch-glue-prefix",
                        rel,
                        line,
                        f"arch-glue function {name} must start with 'Arch'",
                    )
                )
    return violations


def parse_module_call(
    args: list[tuple[str, int]],
    cmake_file: Path,
    root: Path,
    violations: list[Violation],
) -> ModuleInfo | None:
    """Parse one add_arm64_module() or add_x86_module() call and validate its keyword syntax."""
    rel_cmake = cmake_file.relative_to(root).as_posix()
    if not args:
        return None
    name = args[0][0]
    cmd_line = args[0][1]
    layer: int | None = None
    shared = False
    depends: list[tuple[str, int]] = []
    mode: str | None = None

    i = 1
    while i < len(args):
        tok, tok_line = args[i]
        if tok == "SHARED":
            shared = True
            mode = None
        elif tok == "LAYER":
            if i + 1 >= len(args):
                violations.append(
                    Violation("module-syntax", rel_cmake, tok_line, f"{name}: missing LAYER value")
                )
                return None
            val_tok, _ = args[i + 1]
            if not re.fullmatch(r"[1-8]", val_tok):
                violations.append(
                    Violation(
                        "module-syntax",
                        rel_cmake,
                        tok_line,
                        f"{name}: LAYER must be 1..8, got {val_tok!r}",
                    )
                )
                return None
            layer = int(val_tok)
            i += 1
            mode = None
        elif tok in ("SOURCES", "DEPENDS"):
            mode = tok
        elif mode == "DEPENDS":
            depends.append((tok, tok_line))
        i += 1

    if layer is None:
        violations.append(
            Violation("module-syntax", rel_cmake, cmd_line, f"{name}: missing LAYER argument")
        )
        return None

    return ModuleInfo(
        name=name,
        layer=layer,
        shared=shared,
        directory=cmake_file.parent.resolve(),
        cmake_rel=rel_cmake,
        line=cmd_line,
        depends=depends,
    )


def is_strictly_inside(path: Path, parent: Path) -> bool:
    """Return True when path is a strict descendant of parent."""
    try:
        rel = path.relative_to(parent)
    except ValueError:
        return False
    return len(rel.parts) > 0


def check_cmake_files(
    arch_dir: Path,
    root: Path,
    module_command: str = "add_arm64_module",
) -> list[Violation]:
    """Check CMakeLists.txt source paths and module dependency rules."""
    violations: list[Violation] = []
    modules: dict[str, ModuleInfo] = {}
    extra_links: list[tuple[str, list[tuple[str, int]]]] = []

    for cmake_file in sorted(arch_dir.rglob("CMakeLists.txt")):
        rel_cmake = cmake_file.relative_to(root).as_posix()
        text = cmake_file.read_text(encoding="utf-8", errors="replace")
        commands = parse_cmake_commands(text)
        for cmd_name, _, args in commands:
            if cmd_name in SOURCE_LIST_COMMANDS:
                for tok, tok_line in args:
                    if tok.endswith(CMAKE_SOURCE_EXTENSIONS) and ("/" in tok or ".." in tok):
                        violations.append(
                            Violation(
                                "cmake-source-path",
                                rel_cmake,
                                tok_line,
                                f'source "{tok}" must live in the CMakeLists.txt directory',
                            )
                        )

            if cmd_name == module_command:
                mod = parse_module_call(args, cmake_file, root, violations)
                if mod is not None:
                    if mod.name in modules:
                        violations.append(
                            Violation(
                                "duplicate-module",
                                rel_cmake,
                                mod.line,
                                f"duplicate module target {mod.name}",
                            )
                        )
                    else:
                        modules[mod.name] = mod
            elif cmd_name == "target_link_libraries" and args:
                target = args[0][0]
                deps = [
                    (tok, tok_line)
                    for tok, tok_line in args[1:]
                    if tok not in {"PRIVATE", "PUBLIC", "INTERFACE"}
                ]
                if deps:
                    extra_links.append((target, deps))

    for target, deps in extra_links:
        if target in modules:
            modules[target].depends.extend(deps)

    # Validate module-to-module dependency rules (Rules 3-5) and acyclicity.
    internal_edges: dict[str, set[str]] = {name: set() for name in modules}
    for mod in modules.values():
        seen_deps: set[str] = set()
        for dep_name, dep_line in mod.depends:
            if dep_name in seen_deps:
                continue
            seen_deps.add(dep_name)
            if dep_name not in modules:
                continue
            if dep_name == mod.name:
                violations.append(
                    Violation(
                        "module-dependency",
                        mod.cmake_rel,
                        dep_line,
                        f"{mod.name} cannot depend on itself",
                    )
                )
                continue

            internal_edges[mod.name].add(dep_name)
            dep = modules[dep_name]

            if dep.layer > mod.layer:
                violations.append(
                    Violation(
                        "module-dependency",
                        mod.cmake_rel,
                        dep_line,
                        f"{mod.name} (L{mod.layer}) depends on higher-layer {dep.name} (L{dep.layer})",
                    )
                )
            elif dep.layer == mod.layer:
                same_ok = is_strictly_inside(dep.directory, mod.directory) or (
                    dep.shared
                    and is_strictly_inside(mod.directory, dep.directory.parent)
                    and mod.directory != dep.directory
                    and not is_strictly_inside(mod.directory, dep.directory)
                )
                if not same_ok:
                    violations.append(
                        Violation(
                            "module-dependency",
                            mod.cmake_rel,
                            dep_line,
                            f"{mod.name} (L{mod.layer}) has disallowed same-layer dependency on {dep.name}",
                        )
                    )
            else:
                if is_strictly_inside(dep.directory, mod.directory) or is_strictly_inside(
                    mod.directory, dep.directory
                ):
                    violations.append(
                        Violation(
                            "module-dependency",
                            mod.cmake_rel,
                            dep_line,
                            f"{mod.name} (L{mod.layer}) and lower-layer {dep.name} (L{dep.layer}) share an ancestor directory",
                        )
                    )

    remaining = set(modules.keys())
    while remaining:
        peeled = {name for name in remaining if not (internal_edges[name] & remaining)}
        if not peeled:
            break
        remaining -= peeled
    if remaining:
        cycle_names = ", ".join(sorted(remaining))
        first = modules[sorted(remaining)[0]]
        violations.append(
            Violation(
                "module-cycle",
                first.cmake_rel,
                first.line,
                f"dependency cycle involving modules: {cycle_names}",
            )
        )

    return violations


def check_forbidden_angle_includes(
    scan_dir: Path,
    root: Path,
    forbidden: dict[str, str],
) -> list[Violation]:
    """Check that files under scan_dir do not include forbidden angle headers."""
    violations: list[Violation] = []
    for path in sorted(scan_dir.rglob("*")):
        if not path.is_file() or path.suffix not in SCAN_EXTENSIONS:
            continue
        rel = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        cleaned = strip_c_comments(text)
        for match in ANGLE_INCLUDE_PATTERN.finditer(cleaned):
            target = match.group(1)
            if target in forbidden:
                line = cleaned.count("\n", 0, match.start()) + 1
                violations.append(
                    Violation(
                        "forbidden-include",
                        rel,
                        line,
                        f"include <{target}> is not allowed: {forbidden[target]}",
                    )
                )
    return violations


def run_checks(root: Path) -> list[Violation]:
    """Run all layout checks under <root>."""
    arch_dir = root / "kernel/arch/aarch64"
    if not arch_dir.is_dir():
        raise FileNotFoundError(f"missing directory: {arch_dir}")

    violations: list[Violation] = []
    violations.extend(check_quoted_includes(arch_dir, root))
    violations.extend(check_directories_and_public_headers(arch_dir, root, "arm64"))
    violations.extend(check_cmake_files(arch_dir, root, "add_arm64_module"))

    x86_dir = root / "kernel/arch/x86"
    if x86_dir.is_dir():
        violations.extend(check_quoted_includes(x86_dir, root))
        violations.extend(check_directories_and_public_headers(x86_dir, root, "x86"))
        violations.extend(check_cmake_files(x86_dir, root, "add_x86_module"))
    violations.extend(check_kernel_include_arch_targets(root))
    violations.extend(check_kernel_include_arch_symbols(root))

    for optional_rel in (
        "kernel/interrupts",
        "kernel/include/interrupts",
    ):
        optional_dir = root / optional_rel
        if optional_dir.is_dir():
            violations.extend(check_quoted_includes(optional_dir, root))

    boundary_rules = (
        (
            "kernel/arch/x86/interrupts/lock",
            {
                "x86/apic.h": "lock leaf must not depend on APIC",
                "x86/pic.h": "lock leaf must not depend on PIC",
                "arch/x86/apic.h": "lock leaf must not depend on APIC",
                "arch/x86/pic.h": "lock leaf must not depend on PIC",
                "x86/apic_driver.h": "lock leaf must not depend on APIC driver",
                "x86/pic_driver.h": "lock leaf must not depend on PIC driver",
                "x86/interrupts.h": "lock leaf must not depend on x86 interrupts",
                "arch/x86/interrupts.h": "lock leaf must not depend on x86 interrupts",
            },
        ),
        (
            "kernel/arch/x86/interrupts/pic",
            {
                "x86/apic.h": "use <x86/interrupt_lock.h> for X86InterruptLock and X86InterruptUnlock",
                "arch/x86/apic.h": "use <x86/interrupt_lock.h> for X86InterruptLock and X86InterruptUnlock",
                "x86/apic_driver.h": "PIC must not depend on APIC driver",
                "x86/interrupts.h": "use <x86/interrupt_lock.h> for X86InterruptLock and X86InterruptUnlock",
                "arch/x86/interrupts.h": "use <x86/interrupt_lock.h> for X86InterruptLock and X86InterruptUnlock",
            },
        ),
        (
            "kernel/arch/x86/interrupts/apic",
            {
                "x86/pic.h": "dispatch PIC mode in api.c instead",
                "arch/x86/pic.h": "dispatch PIC mode in api.c instead",
                "x86/pic_driver.h": "dispatch PIC mode in api.c instead",
            },
        ),
        (
            "kernel/interrupts/resources",
            {
                "interrupts/bus_handler.h": "resources must not depend on bus_handler",
                "interrupts/bus_handler_internal.h": "resources must not depend on bus_handler",
                "interrupts/controller.h": "resources must not depend on controller",
                "interrupts/controller_internal.h": "resources must not depend on controller",
                "interrupts/core.h": "resources must not depend on interrupts core",
                "interrupts/group.h": "resources must not depend on group.h",
            },
        ),
        (
            "kernel/interrupts/controller",
            {
                "interrupts/core.h": "controller must not depend on interrupts core",
                "interrupts/bus_handler.h": "controller must not depend on bus_handler",
                "interrupts/bus_handler_internal.h": "controller must not depend on bus_handler",
                "interrupts/resources.h": "controller must not depend on resources",
                "interrupts/group.h": "controller must not depend on group.h",
            },
        ),
        (
            "kernel/interrupts/bus_handler",
            {
                "interrupts/core.h": "bus_handler must not depend on interrupts core",
                "interrupts/controller.h": "bus_handler must not depend on controller",
                "interrupts/controller_internal.h": "bus_handler must not depend on controller",
                "interrupts/group.h": "bus_handler must not depend on group.h",
                "interrupts/interrupts.h": "pass InterruptFunctionTable_t to InterruptBusHandlerInvoke instead",
            },
        ),
        (
            "kernel/interrupts/core",
            {"interrupts/group.h": "interrupts core must not depend on group.h"},
        ),
    )
    for rel_dir, forbidden in boundary_rules:
        scan_dir = root / rel_dir
        if scan_dir.is_dir():
            violations.extend(check_forbidden_angle_includes(scan_dir, root, forbidden))

    violations.sort(key=lambda v: (v.category, v.path, v.line, v.message))
    return violations


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="Repository root containing kernel/arch/aarch64",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Exit non-zero when any layout violation is found (default)",
    )
    parser.add_argument(
        "--report-only",
        action="store_true",
        help="Exit zero even when layout violations are found",
    )
    args = parser.parse_args()

    violations = run_checks(args.root.resolve())
    counts: dict[str, int] = {}
    for violation in violations:
        print(violation.format())
        counts[violation.category] = counts.get(violation.category, 0) + 1

    if violations:
        breakdown = ", ".join(f"{cat}={counts[cat]}" for cat in sorted(counts))
        print(f"Summary: {len(violations)} violations ({breakdown})")
    else:
        print("Summary: 0 violations")

    if violations and not args.report_only:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
