// Tree-sitter grammar for the Jaco language.
// Deliberately permissive, like the language itself: the goal is faithful
// highlighting and structural editing, not rejection of every C-ism.

const PRIMITIVE_TYPES = [
  'i1', 'i2', 'i4', 'i8', 'i16', 'i32', 'i64', 'i128',
  'u1', 'u2', 'u4', 'u8', 'u16', 'u32', 'u64', 'u128',
  'f16', 'f32', 'f64', 'bool', 'char', 'string', 'void', 'any', 'auto',
  'null', 'nullptr', 'nullref',
];

module.exports = grammar({
  name: 'jaco',

  extras: $ => [
    /\s/,
    $.line_comment,
    $.block_comment,
    $.preproc,
    'const',
    'volatile',
  ],

  word: $ => $.identifier,

  conflicts: $ => [
    [$._expression, $.type],
    [$._item, $._statement],
    [$.function_declaration, $.field_declaration, $.constructor_declaration],
    [$.if_statement, $.parenthesized_expression],
    [$.while_statement, $.parenthesized_expression],
    [$.switch_statement, $.parenthesized_expression],
    [$.match_statement, $.parenthesized_expression],
    [$.expression_statement, $.for_statement],
    [$.case_clause],
    [$.do_while_statement, $.parenthesized_expression],
  ],

  rules: {
    source_file: $ => repeat($._item),

    // ---------------------------------------------------------------- extras
    line_comment: $ => token(seq('//', /[^\n]*/)),
    block_comment: $ => token(seq('/*', /[^*]*\*+([^/*][^*]*\*+)*/, '/')),
    preproc: $ => token(seq('#', /[^\n]*/)),

    // ------------------------------------------------------------ primitives
    identifier: $ => /[A-Za-z_][A-Za-z0-9_]*/,
    primitive_type: $ => choice(...PRIMITIVE_TYPES.map(name => token(prec(2, name)))),
    integer: $ => /(0[xX][0-9a-fA-F]+|\d+)/,
    float: $ => /(\d+\.\d+([eE][+-]?\d+)?|\d+[eE][+-]?\d+)[fF]?/,
    string: $ => /"([^"\\\n]|\\.)*"/,
    boolean: $ => choice('true', 'false'),
    null: $ => choice('null', 'nullptr', 'nullref'),
    default_arg: $ => 'default',

    // ------------------------------------------------------------------ types
    type: $ => choice(
      $.primitive_type,
      $.identifier,
      $.generic_type,
      $.pointer_type,
      $.array_type,
      $.function_type,
    ),
    generic_type: $ => prec(-1, seq(field('name', $.identifier), '<',
                                  commaSep1($.type), '>')),
    function_type: $ => prec.right(1, seq('fn', '(', optional(commaSep1($.type)), ')',
                                   optional(seq('->', $.type)))),
    pointer_type: $ => prec(1, seq(field('base', $.type), choice('*', '**'))),
    array_type: $ => prec(1, seq(field('base', $.type), '[', ']')),

    // ------------------------------------------------------------------ items
    _item: $ => choice(
      $.import_declaration,
      $.using_directive,
      $.namespace_declaration,
      $.function_declaration,
      $.struct_declaration,
      $.class_declaration,
      $.enum_declaration,
      $.typedef_declaration,
      $.extern_block,
      $.variable_declaration,
      $._statement,
    ),

    import_declaration: $ => choice(
      seq('import', field('path', $.import_path), optional(';')),
      seq('from', field('path', $.import_path), 'import', '{',
          commaSep1($.identifier), '}', optional(';')),
    ),
    import_path: $ => seq($.identifier, repeat(seq(choice('/', '.'), choice($.identifier, '*')))),

    using_directive: $ => seq('using', 'namespace', $.identifier,
                              repeat(seq(choice('::', '.'), $.identifier)), optional(';')),

    namespace_declaration: $ => seq('namespace', field('name', $.identifier), $.block),

    generic_parameters: $ => seq('<', commaSep1($.identifier), '>'),

    parameter: $ => seq(field('type', $.type), optional(field('name', $.identifier)),
                        optional(seq('=', $._expression))),
    variadic_parameter: $ => choice(
      seq(field('type', $.type), '...', optional(field('name', $.identifier))),
      '...'),
    parameters: $ => seq('(', optional(seq(choice($.parameter, $.variadic_parameter),
                                           repeat(seq(',', choice($.parameter, $.variadic_parameter))))), ')'),

    function_declaration: $ => seq(
      repeat(choice('public', 'private')),
      optional('export'),
      'fn', field('name', $.identifier), optional($.generic_parameters),
      field('parameters', $.parameters),
      optional(seq('->', field('return_type', $.type))),
      field('body', $.block),
    ),

    struct_declaration: $ => seq(
      'struct', field('name', $.identifier), optional($.generic_parameters), '{',
      repeat($._member), '}'),
    class_declaration: $ => seq(
      'class', field('name', $.identifier), optional($.generic_parameters),
      optional(seq(':', field('parent', $.identifier))), '{',
      repeat($._member), '}'),
    _member: $ => choice(
      $.field_declaration,
      $.function_declaration,
      $.constructor_declaration,
      $.enum_declaration,
      $.visibility_section,
    ),
    visibility_section: $ => seq(choice('public', 'private'), ':'),
    field_declaration: $ => seq(
      repeat(choice('public', 'private', 'static', 'mutable', 'const')),
      field('type', $.type), commaSep1(field('name', $.identifier)),
      optional(seq('=', $._expression)), optional(';'),
    ),
    constructor_declaration: $ => seq(
      repeat(choice('public', 'private')),
      choice(seq('constructor', $.parameters),
             seq(field('name', $.identifier), $.parameters)),
      optional(choice('set_all', 'zero_all')),
      $.block,
    ),

    enum_declaration: $ => seq(
      'enum', field('name', $.identifier), optional(seq(':', $.type)), '{',
      repeat(seq($.identifier, optional(seq('=', $._expression)), optional(','))),
      '}'),

    typedef_declaration: $ => seq('typedef', $.type, field('name', $.identifier), optional(';')),

    extern_block: $ => seq(
      'extern', '"C"', 'from', field('library', choice($.identifier, $.string)),
      optional(seq('using', field('import_library', choice($.identifier, $.string)))),
      '{', repeat($.extern_declaration), '}'),
    extern_declaration: $ => seq(field('return_type', $.type), field('name', $.identifier),
                                 $.parameters, optional(';')),

    // ------------------------------------------------------------- statements
    block: $ => seq('{', repeat($._item), '}'),

    _statement: $ => choice(
      $.block,
      $.variable_declaration,
      $.expression_statement,
      $.if_statement,
      $.while_statement,
      $.do_while_statement,
      $.for_statement,
      $.foreach_statement,
      $.switch_statement,
      $.match_statement,
      $.return_statement,
      $.break_statement,
      $.continue_statement,
      $.function_declaration,
    ),

    variable_declaration: $ => prec.right(20, seq(
      repeat(choice('const', 'static', 'mutable', 'constexpr')),
      field('type', $.type), field('name', $.identifier),
      optional(choice(
        seq('=', $._expression),
        $.brace_initializer,
        $.paren_initializer,
      )),
      optional(';'),
    )),

    brace_initializer: $ => seq('{', optional(seq(
      choice($.designated_initializer, $._expression),
      repeat(seq(',', choice($.designated_initializer, $._expression))),
      optional(','))), '}'),
    designated_initializer: $ => seq('.', field('name', $.identifier), '=', $._expression),
    paren_initializer: $ => seq('(', optional(seq($._expression,
                                                 repeat(seq(',', $._expression)))), ')'),

    expression_statement: $ => seq($._expression, optional(';')),

    if_statement: $ => prec.right(seq('if', optional('('), $._expression, optional(')'),
                           $._statement, optional(seq('else', $._statement)))),

    while_statement: $ => seq('while', optional('('), $._expression, optional(')'), $._statement),
    do_while_statement: $ => seq('do', $._statement, 'while', optional('('), $._expression, optional(')')),
    for_statement: $ => choice(
      seq('for', optional('('),
          optional(choice($.for_initializer, $._expression)), ';',
          optional($._expression), ';',
          optional($._expression), optional(')'), $._statement),
      seq('for', field('name', $.identifier), 'in', $._expression, $._statement),
    ),
    for_initializer: $ => prec.right(seq(
      optional('const'),
      field('type', $.type), field('name', $.identifier),
      optional(seq('=', $._expression)))),
    foreach_statement: $ => seq('foreach', '(', commaSep1($.identifier), 'in', $._expression,
                                ')', $._statement),
    switch_statement: $ => seq('switch', optional('('), $._expression, optional(')'), '{',
                               repeat($.case_clause), '}'),
    case_clause: $ => seq(choice(seq('case', $._expression, ':'), seq('default', ':')),
                          repeat($._statement)),
    match_statement: $ => seq('match', optional('('), $._expression, optional(')'), '{',
                              repeat($.match_arm), '}'),
    match_arm: $ => seq($.match_pattern, '=>', $._statement),
    match_pattern: $ => choice($._expression, seq($._expression, '..', $._expression), '_'),

    return_statement: $ => prec.right(seq('return', optional($._expression), optional(';'))),
    break_statement: $ => seq('break', optional(';')),
    continue_statement: $ => seq('continue', optional(';')),

    // ------------------------------------------------------------ expressions
    _expression: $ => choice(
      $.assignment_expression,
      $.ternary_expression,
      $.binary_expression,
      $.unary_expression,
      $.cast_expression,
      $.postfix_expression,
      $.call_expression,
      $.index_expression,
      $.member_expression,
      $.range_expression,
      $.identifier,
      $.integer,
      $.float,
      $.string,
      $.boolean,
      $.null,
      $.default_arg,
      $.array_literal,
      $.object_literal,
      $.lambda_expression,
      $.parenthesized_expression,
    ),

    parenthesized_expression: $ => seq('(', $._expression, ')'),

    assignment_expression: $ => prec.right(1, seq(
      $._expression, choice('=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>='),
      $._expression)),

    ternary_expression: $ => prec.right(2, seq($._expression, '?', $._expression, ':', $._expression)),

    binary_expression: $ => {
      const table = [
        ['||', 3], ['&&', 4], ['|', 5], ['^', 6], ['&', 7],
        ['==', 8], ['!=', 8], ['<', 9], ['<=', 9], ['>', 9], ['>=', 9],
        ['<<', 10], ['>>', 10], ['+', 11], ['-', 11], ['*', 12], ['/', 12], ['%', 12],
        ['**', 13],
      ];
      return choice(...table.map(([operator, precedence]) =>
        prec.left(precedence, seq($._expression, field('operator', operator), $._expression))));
    },

    range_expression: $ => prec.left(10, seq($._expression, '..', $._expression)),

    unary_expression: $ => prec.right(14, seq(choice('!', '-', '+', '~', '++', '--'), $._expression)),

    cast_expression: $ => prec.right(13, choice(
      seq('(', $.type, ')', $._expression),
      seq($._expression, 'as', $.type),
      seq(choice('static_cast', 'dynamic_cast', 'bit_cast'), '<', $.type, '>',
          '(', $._expression, ')'),
    )),

    call_expression: $ => prec(15, seq(field('function', $._expression),
                                      '(', optional(seq($._expression,
                                                       repeat(seq(',', $._expression)))), ')')),
    index_expression: $ => prec(15, seq(field('object', $._expression), '[', $._expression, ']')),
    member_expression: $ => prec(15, seq(field('object', $._expression),
                                        choice('.', '->', '::'), field('member', $.identifier))),
    postfix_expression: $ => prec(15, seq($._expression, choice('++', '--'))),

    array_literal: $ => seq('[', optional(seq($._expression,
                                             repeat(seq(',', $._expression)))), ']'),
    object_literal: $ => prec(2, seq(field('type', $.identifier), '{',
                                    optional(seq(
                                      choice($.named_field, $._expression),
                                      repeat(seq(',', choice($.named_field, $._expression)))),
                                    ), '}')),
    named_field: $ => seq(field('name', $.identifier), ':', $._expression),

    lambda_expression: $ => seq(
      choice('lambda', 'fn'), optional($.parameters),
      optional(seq('->', $.type)), '=>', choice($._expression, $.block)),
  },
});

function commaSep1(rule) {
  return seq(rule, repeat(seq(',', rule)));
}




