"""Translate the C raylib headers (vendor/raylib/*.h) into Jaco binding files.

Usage:
    python tools/translate_raylib.py raylib vendor/raylib/raylib.h std/raylib/raylib.ja

Only declarations are translated: #define constants, enums, data structs,
type aliases and extern function declarations. Header-only inline helpers
(raymath, most of rcamera/rgestures) are not exported by the library, so they
are not translated here.
"""
import re
import sys
from pathlib import Path

NOISE_MACROS = {
    "RLAPI", "RMAPI", "RCAPI", "RGAPI", "RGSAPI", "RLGL_IMPLEMENTATION", "RAYMATH_IMPLEMENTATION",
    "RAYLIB_IMPLEMENTATION", "RLGL_STANDALONE", "RL_CALLOC", "RL_MALLOC", "RL_FREE", "RL_REALLOC",
    "CLITERAL",
}

INT_TYPES = {
    "char": "i8",
    "signed char": "i8",
    "unsigned char": "u8",
    "short": "i16",
    "short int": "i16",
    "unsigned short": "u16",
    "unsigned short int": "u16",
    "int": "i32",
    "signed": "i32",
    "signed int": "i32",
    "unsigned": "u32",
    "unsigned int": "u32",
    "long": "i32",
    "unsigned long": "u32",
    "long long": "i64",
    "unsigned long long": "u64",
    "long int": "i32",
    "unsigned long int": "u32",
    "size_t": "u64",
    "intptr_t": "i64",
    "uintptr_t": "u64",
    "float": "f32",
    "double": "f64",
    "bool": "bool",
    "void": "void",
}


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def translate_type(c_type):
    """Turn a C type into a Jaco type. Returns (type_text, is_function_pointer)."""
    text = " ".join(c_type.replace("*", " * ").split())
    if re.search(r"\(\s*\*\s*\)", text):
        return "P", True
    stars = text.count("*")
    base = " ".join(text.replace("*", " ").split())
    base = re.sub(r"\b(const|volatile|struct|enum|register|inline)\b", " ", base)
    base = " ".join(base.split())
    if base in INT_TYPES:
        mapped = INT_TYPES[base]
    elif re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", base):
        mapped = base
    else:
        mapped = "i64"
    if stars > 0:
        if base == "char":
            mapped = "char"
        mapped += "**" * (stars // 2) + "*" * (stars % 2)
    return mapped, False


def split_params(text):
    parts = []
    depth = 0
    current = ""
    for char in text:
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
        if char == "," and depth == 0:
            parts.append(current)
            current = ""
        else:
            current += char
    if current.strip():
        parts.append(current)
    return [part.strip() for part in parts]


def translate_param(param):
    text = param.strip()
    if text in ("void", ""):
        return None
    if text == "...":
        return "any..."
    pointer_match = re.search(r"\(\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)", text)
    if pointer_match:
        return "P " + pointer_match.group(1)
    array_match = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*\[[^\]]*\]\s*$", text)
    if array_match:
        name = array_match.group(1)
        element = text[:array_match.start(1)].strip()
        translated, _ = translate_type(element)
        return translated + "* " + name
    name_match = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*$", text)
    name = ""
    type_text = text
    if name_match and name_match.start() > 0:
        before = text[:name_match.start()].strip()
        if before:
            name = name_match.group(1)
            type_text = before
    translated, _ = translate_type(type_text)
    return (translated + " " + name).strip()


def translate_struct(name, body, blocks, struct_fields):
    output = [f"struct {name} {{"]
    fields = []
    for declaration in body.replace(";", ";\n").split("\n"):
        declaration = declaration.strip()
        if declaration.endswith(";"):
            declaration = declaration[:-1]
        if not declaration:
            continue
        array_match = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*\[\s*(\d+)\s*\]\s*$", declaration)
        if array_match:
            field_name = array_match.group(1)
            count = int(array_match.group(2))
            element_type = declaration[:array_match.start(1)].strip()
            translated, _ = translate_type(element_type)
            for index in range(count):
                output.append(f"    {translated} {field_name}{index};")
                fields.append(f"{field_name}{index}")
            continue
        name_match = re.search(r"([A-Za-z_][A-Za-z0-9_]*)\s*$", declaration)
        if not name_match:
            continue
        field_name = name_match.group(1)
        type_text = declaration[:name_match.start()].strip()
        if not type_text:
            continue
        translated, _ = translate_type(type_text)
        output.append(f"    {translated} {field_name};")
        fields.append(field_name)
    output.append("}")
    output.append("")
    struct_fields[name] = fields
    blocks.extend(output)


def translate_enum(name, body, blocks):
    if name in ("bool", "int", "char", "void"):
        return
    body = " ".join(body.split())
    output = [f"enum {name} {{"]
    for member in body.split(","):
        member = member.strip()
        if not member:
            continue
        if "=" in member:
            member_name, value = member.split("=", 1)
            output.append(f"    {member_name.strip()} = {value.strip()},")
        else:
            output.append(f"    {member},")
    output.append("}")
    output.append("")
    blocks.extend(output)


def translate_define(line, defines, globals_, struct_fields):
    match = re.match(r"#define\s+([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?\s*(.*)", line)
    if not match:
        return
    name, params, value = match.group(1), match.group(2), match.group(3).strip()
    if name in NOISE_MACROS or params:
        return
    if not value or value.endswith("\\") or "##" in value:
        return
    literal = re.match(r"CLITERAL\(([A-Za-z_][A-Za-z0-9_]*)\)\s*\{\s*([^}]*)\}", value)
    if literal:
        type_name, body = literal.group(1), literal.group(2)
        fields = struct_fields.get(type_name, [])
        values = [part.strip() for part in body.split(",") if part.strip()]
        if fields and len(fields) == len(values):
            pairs = ", ".join(f"{field}: {item}" for field, item in zip(fields, values))
            globals_.append(f"{type_name} {name} = {type_name} {{ {pairs} }}")
        return
    if "CLITERAL" in value:
        return
    defines.append(f"#define {name} {value}")


def translate_header(name, source_path, output_path, api_macro="RLAPI", skip_types=False):
    raw = source_path.read_text(encoding="utf-8", errors="replace")
    text = strip_comments(raw)

    defines = []
    globals_ = []
    enums = []
    structs = []
    struct_fields = {}

    for line in text.split("\n"):
        if line.strip().startswith("#define"):
            translate_define(line.strip(), defines, globals_, struct_fields)

    pattern = re.compile(
        r"typedef\s+(struct|enum)\s*([A-Za-z_][A-Za-z0-9_]*)?\s*\{(.*?)\}\s*([A-Za-z_][A-Za-z0-9_]*)\s*;",
        re.S)
    for match in pattern.finditer(text):
        kind, body, alias = match.group(1), match.group(3), match.group(4)
        if kind == "struct":
            translate_struct(alias, body, structs, struct_fields)
        else:
            translate_enum(alias, body, enums)

    # color-style literals need the struct field names, so redo the defines now
    defines = []
    globals_ = []
    for line in text.split("\n"):
        if line.strip().startswith("#define"):
            translate_define(line.strip(), defines, globals_, struct_fields)

    typedefs = []
    for match in re.finditer(r"typedef\s+[^;()]*\(\s*\*\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)\s*\([^;]*\)\s*;", text):
        typedefs.append(f"typedef i64 {match.group(1)};")
    struct_names = set(struct_fields.keys())
    for match in re.finditer(r"typedef\s+(.+?)\s*([A-Za-z_][A-Za-z0-9_]*)\s*;", text):
        target_c, alias = match.group(1), match.group(2)
        if re.search(r"[{}()]", target_c):
            continue
        target, is_pointer = translate_type(target_c)
        if is_pointer:
            target = "i64"
        if target == alias:
            if alias not in struct_names:
                typedefs.append(f"typedef i64 {alias};")
        else:
            typedefs.append(f"typedef {target} {alias};")

    if skip_types:
        enums = []
        structs = []
        typedefs = []

    externs = []
    externs.append("extern \"C\" from RAYLIB_LIBRARY using RAYLIB_IMPORT_LIBRARY {")
    position = 0
    while True:
        start = text.find(api_macro, position)
        if start < 0:
            break
        line_start = text.rfind("\n", 0, start) + 1
        if text[line_start:start].lstrip().startswith("#"):
            position = start + len(api_macro)
            continue
        segment = text[start + len(api_macro):]
        match = re.match(r"\s*(.*?)\s*([A-Za-z_][A-Za-z0-9_]*)\s*\(", segment, re.S)
        if not match:
            position = start + len(api_macro)
            continue
        return_c, function_name = match.group(1), match.group(2)
        open_index = match.end() - 1
        depth = 0
        close_index = open_index
        while close_index < len(segment):
            char = segment[close_index]
            if char == "(":
                depth += 1
            elif char == ")":
                depth -= 1
                if depth == 0:
                    break
            close_index += 1
        params_c = segment[open_index + 1:close_index]
        position = start + len(api_macro) + close_index + 1
        return_type, is_pointer = translate_type(return_c)
        if is_pointer:
            return_type = "i64"
        translated_params = []
        for param in split_params(params_c):
            translated = translate_param(param)
            if translated:
                translated_params.append(translated)
        externs.append(f"    {return_type} {function_name}({', '.join(translated_params)});")
    externs.append("}")

    lines = []
    lines.append(f"/* raylib bindings for Jaco - generated from {source_path.name} by tools/translate_raylib.py */")
    lines.append("")
    lines.append("#ifndef RAYLIB_LIBRARY")
    lines.append("#ifdef JACO_OS_WINDOWS")
    lines.append("#define RAYLIB_LIBRARY \"test_ports/raylib.dll\"")
    lines.append("#define RAYLIB_IMPORT_LIBRARY \"test_ports/raylibdll.lib\"")
    lines.append("#else")
    lines.append("#define RAYLIB_LIBRARY \"test_ports/libraylib.so\"")
    lines.append("#define RAYLIB_IMPORT_LIBRARY \"test_ports/libraylib.so\"")
    lines.append("#endif")
    lines.append("#endif")
    lines.append("")
    lines.append("namespace raylib {")
    lines.extend(defines)
    lines.append("")
    lines.extend(enums)
    lines.extend(structs)
    lines.extend(typedefs)
    lines.append("")
    lines.extend(globals_)
    lines.append("")
    lines.extend(externs)
    lines.append("}")
    lines.append("")
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text("\n".join(lines), encoding="utf-8")
    print(f"wrote {output_path} ({len(lines)} lines)")


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 1
    name, source, output = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3])
    api_macro = sys.argv[4] if len(sys.argv) > 4 else "RLAPI"
    skip_types = len(sys.argv) > 5 and sys.argv[5] == "skip-types"
    translate_header(name, source, output, api_macro, skip_types)
    return 0


if __name__ == "__main__":
    sys.exit(main())
