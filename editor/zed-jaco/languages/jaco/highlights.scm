; Highlighting for the Jaco tree-sitter grammar.

[
  "fn" "struct" "class" "enum" "namespace" "import" "from" "using" "extern"
  "typedef" "return" "break" "continue" "if" "else" "while" "do" "for"
  "foreach" "in" "switch" "case" "default" "match" "constructor" "public"
  "private" "static" "mutable" "const" "constexpr" "as" "lambda"
  "set_all" "zero_all" "static_cast" "dynamic_cast" "bit_cast"
] @keyword

; its own capture so a theme can colour it differently (falls back to keyword)
"export" @keyword.modifier

(visibility_section) @keyword

[
  "true" "false"
] @constant.builtin

(boolean) @constant.builtin
; null, nullptr and nullref share one node; the capture is its own so a theme
; can colour them apart from true/false (falls back to constant.builtin)
(null) @constant.null
(default_arg) @constant.builtin
(match_pattern "_" @constant.builtin)

(primitive_type) @type.builtin
(type (identifier) @type)
(generic_type name: (identifier) @type)
(generic_parameters (identifier) @type.parameter)

(struct_declaration name: (identifier) @type)
(class_declaration name: (identifier) @type)
(class_declaration parent: (identifier) @type)
(enum_declaration name: (identifier) @type)
(typedef_declaration name: (identifier) @type)

(namespace_declaration name: (identifier) @namespace)
(using_directive (identifier) @module)
(import_path) @string.special.path

(function_declaration name: (identifier) @function)
(extern_declaration name: (identifier) @function)
(constructor_declaration name: (identifier) @constructor)

(call_expression function: (identifier) @function.call)
(call_expression function: (member_expression member: (identifier) @function.method))

(member_expression member: (identifier) @property)
(named_field name: (identifier) @property)
(designated_initializer name: (identifier) @property)
(field_declaration name: (identifier) @property)

(parameter name: (identifier) @variable.parameter)
(variable_declaration name: (identifier) @variable)
(identifier) @variable

(integer) @number
(float) @number.float
(string) @string

(line_comment) @comment
(block_comment) @comment
(preproc) @preproc

[
  "=" "+=" "-=" "*=" "/=" "%=" "&=" "|=" "^=" "<<=" ">>="
  "?" ":" "::" "." "->" ".." "=>" "!" "~" "++" "--"
  "*" "/" "%" "+" "-" "**"
  "<" ">" "<=" ">=" "==" "!=" "<<" ">>"
  "&" "^" "|" "&&" "||"
] @operator

[
  "(" ")" "[" "]" "{" "}"
] @punctuation.bracket

[
  "," ";"
] @punctuation.delimiter
