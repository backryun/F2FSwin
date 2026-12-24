# SPDX-License-Identifier: GPL-3.0-only
"""Index explicit function and type definitions under fs/f2fs at a Linux release.

Use uv to supply the pinned C grammar and parse all conditional branches.
This inventory reflects source syntax, without expanding the kernel build macros.
"""

import argparse
import csv
from pathlib import Path
import re

from tree_sitter import Language, Parser
import tree_sitter_c


TYPES = {
    "struct_specifier": "struct",
    "union_specifier": "union",
    "enum_specifier": "enum",
}
KERNEL_ATTRIBUTES = re.compile(
    rb"\b(?:__always_inline|__always_unused|__cold|__exit|__force|__init|__iomem|"
    rb"__maybe_unused|__must_check|__noinline|__percpu|__rcu|__read_mostly|"
    rb"__user|__used|noinline|__nocfi|__latent_entropy|__packed)\b"
    rb"|\b(?:__acquires|__aligned|__alloc_size|__alloc_size__|__assume_aligned|"
    rb"__counted_by|__printf|__releases|__secure_computing)\([^()\n]*\)"
)
COMMENTS_AND_LITERALS = re.compile(
    rb"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\])*\"|'(?:\\.|[^'\\])*'", re.DOTALL
)
DIRECTIVES = re.compile(rb"(?m)^[ \t]*#[^\n]*(?:(?<=\\)\n[^\n]*)*")
# Named declarations emitted by these common kernel macros are directly visible.
OBJECT_MACRO = re.compile(rb"(?:static[ \t]+)?(?:LIST_HEAD|DEFINE_SPINLOCK)[ \t]*\(")


def mask_kernel_attributes(source):
    """Blank selected kernel annotations without changing byte or line offsets."""
    result = bytearray(source)
    previous = 0
    for token in COMMENTS_AND_LITERALS.finditer(source):
        for attribute in KERNEL_ATTRIBUTES.finditer(source, previous, token.start()):
            result[attribute.start():attribute.end()] = b" " * (attribute.end() - attribute.start())
        previous = token.end()
    for attribute in KERNEL_ATTRIBUTES.finditer(source, previous):
        result[attribute.start():attribute.end()] = b" " * (attribute.end() - attribute.start())
    return bytes(result)


def declarator_parts(node):
    """Find the declared name and the operations from outermost to innermost."""
    current = node
    operations = []
    while current is not None:
        if current.type in (
            "identifier", "field_identifier", "type_identifier"
        ):
            return (None if current.is_missing else current), operations
        if current.type in ("pointer_declarator", "array_declarator", "function_declarator"):
            operations.append(current.type)
        child = current.child_by_field_name("declarator")
        if child is None and current.type in (
            "parenthesized_declarator", "attributed_declarator"
        ) and current.named_children:
            child = current.named_children[0]
        current = child
    return None, operations


def walk(root):
    queue = [root]
    while queue:
        node = queue.pop()
        yield node
        queue.extend(reversed(node.named_children))


def top_level(node):
    current = node.parent
    while current is not None:
        if current.type not in ("translation_unit", "ERROR", "preproc_if", "preproc_ifdef",
                                "preproc_else", "preproc_elif", "preproc_elifdef"):
            return False
        current = current.parent
    return True


def index_file(parser, file):
    raw = file.read_bytes()
    prepared = mask_kernel_attributes(raw)
    # Retain both code branches but remove directive lines and macro bodies.
    # This lets the grammar follow a function across nested #if/#else blocks.
    prepared = DIRECTIVES.sub(lambda match: re.sub(rb"[^\n]", b" ", match[0]), prepared)
    root = parser.parse(prepared).root_node
    for node in walk(root):
        if node.type == "function_definition":
            symbol, _ = declarator_parts(node.child_by_field_name("declarator"))
            if (symbol is not None and node.start_point.column == 0 and
                    node.child_by_field_name("body") is not None and
                    symbol.text not in (b"if", b"else", b"while", b"for", b"switch", b"return")):
                yield "function", symbol.text.decode("utf-8"), symbol.start_point.row + 1
        elif node.type in TYPES and node.child_by_field_name("body") is not None:
            symbol = node.child_by_field_name("name")
            if symbol is None:
                yield TYPES[node.type], "(anonymous)", node.start_point.row + 1
            else:
                yield TYPES[node.type], symbol.text.decode("utf-8"), symbol.start_point.row + 1
        elif node.type == "enumerator":
            symbol = node.child_by_field_name("name")
            if symbol is not None:
                yield "enumerator", symbol.text.decode("utf-8"), symbol.start_point.row + 1
        elif node.type == "type_definition":
            for declaration in node.children_by_field_name("declarator"):
                symbol, _ = declarator_parts(declaration)
                if symbol is not None:
                    yield "typedef", symbol.text.decode("utf-8"), symbol.start_point.row + 1
        elif node.type == "declaration" and top_level(node):
            if node.start_point.column != 0:
                continue
            is_extern = any(child.type == "storage_class_specifier" and child.text == b"extern"
                            for child in node.named_children)
            for declaration in node.children_by_field_name("declarator"):
                symbol, operations = declarator_parts(declaration)
                if symbol is None or operations[-1:] == ["function_declarator"]:
                    continue
                if declaration.type == "init_declarator":
                    kind = "initialized_object"
                elif OBJECT_MACRO.match(node.text):
                    kind = "macro_object"
                elif not is_extern:
                    kind = "tentative_object"
                else:
                    continue
                yield kind, symbol.text.decode("utf-8"), symbol.start_point.row + 1


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("linux", type=Path, help="root of the extracted Linux source")
    args.add_argument("output", type=Path, help="output TSV file")
    args = args.parse_args()
    version_lines = (args.linux / "Makefile").read_text(encoding="utf-8").splitlines()
    version = []
    for key in ("VERSION", "PATCHLEVEL", "SUBLEVEL"):
        match = next(line for line in version_lines if line.startswith(f"{key} = "))
        version.append(match.split("=", 1)[1].strip())
    if version[2] == "0":  # The first release of a series is just v7.4.
        version.pop()
    tag = "v" + ".".join(version)
    source_base = "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tree/"
    subdir = args.linux / "fs" / "f2fs"
    parser = Parser(Language(tree_sitter_c.language()))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", encoding="utf-8", newline="") as output:
        writer = csv.writer(output, delimiter="\t", lineterminator="\n")
        writer.writerow(["file", "line", "kind", "symbol", "source"])
        for file in sorted(subdir.iterdir()):
            if file.suffix not in (".c", ".h"):
                continue
            path = file.relative_to(args.linux).as_posix()
            rows = sorted(set(index_file(parser, file)), key=lambda row: (row[2], row[0], row[1]))
            for kind, name, line in rows:
                writer.writerow([path, line, kind, name, f"{source_base}{path}?h={tag}#n{line}"])


if __name__ == "__main__":
    main()
