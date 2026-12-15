#include "tree_sitter/array.h"
#include "tree_sitter/parser.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum TokenType {
    NEWLINE,
    INDENT,
    DEDENT,
    STRING_START,
    STRING_CONTENT,
    ESCAPE_INTERPOLATION,
    STRING_END,
    COMMENT,
    CLOSE_BRACKET,
    CLOSE_PAREN,
    CLOSE_BRACE,
    EXCEPT,
    LINE_CONTINUATION,
    OPEN_BRACKET,
    OPEN_PAREN,
    OPEN_BRACE,
    COMMENTS_KEEP_INDENT,
};

typedef enum {
    SingleQuote = 1 << 0,
    DoubleQuote = 1 << 1,
    BackQuote = 1 << 2,
    Raw = 1 << 3,
    Format = 1 << 4,
    Triple = 1 << 5,
    Bytes = 1 << 6,
} Flags;

typedef struct {
    char flags;
} Delimiter;

static inline Delimiter new_delimiter() { return (Delimiter){0}; }

static inline bool is_format(Delimiter *delimiter) { return delimiter->flags & Format; }

static inline bool is_raw(Delimiter *delimiter) { return delimiter->flags & Raw; }

static inline bool is_triple(Delimiter *delimiter) { return delimiter->flags & Triple; }

static inline bool is_bytes(Delimiter *delimiter) { return delimiter->flags & Bytes; }

static inline int32_t end_character(Delimiter *delimiter) {
    if (delimiter->flags & SingleQuote) {
        return '\'';
    }
    if (delimiter->flags & DoubleQuote) {
        return '"';
    }
    if (delimiter->flags & BackQuote) {
        return '`';
    }
    return 0;
}

static inline void set_format(Delimiter *delimiter) { delimiter->flags |= Format; }

static inline void set_raw(Delimiter *delimiter) { delimiter->flags |= Raw; }

static inline void set_triple(Delimiter *delimiter) { delimiter->flags |= Triple; }

static inline void set_bytes(Delimiter *delimiter) { delimiter->flags |= Bytes; }

static inline void set_end_character(Delimiter *delimiter, int32_t character) {
    switch (character) {
        case '\'':
            delimiter->flags |= SingleQuote;
            break;
        case '"':
            delimiter->flags |= DoubleQuote;
            break;
        case '`':
            delimiter->flags |= BackQuote;
            break;
        default:
            assert(false);
    }
}

typedef struct {
    Array(uint16_t) indents;
    Array(Delimiter) delimiters;
    bool inside_interpolated_string;
    // How deeply brackets nest here, as in CPython's tokenizer. Braces count
    // only outside strings, where they can't delimit an interpolation.
    uint16_t bracket_depth;
    // Set by COMMENTS_KEEP_INDENT: the comment lines up to the next line of
    // code leave the indentation as it is.
    bool comments_keep_indent;
} Scanner;

static inline void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static inline void skip(TSLexer *lexer) { lexer->advance(lexer, true); }

// Returns every bracket, valid here or not, so that the nesting depth stays in
// step with the source.
static bool scan_bracket(Scanner *scanner, TSLexer *lexer) {
    enum TokenType symbol;
    switch (lexer->lookahead) {
        case '[': symbol = OPEN_BRACKET; break;
        case '(': symbol = OPEN_PAREN; break;
        case '{': symbol = OPEN_BRACE; break;
        case ']': symbol = CLOSE_BRACKET; break;
        case ')': symbol = CLOSE_PAREN; break;
        case '}': symbol = CLOSE_BRACE; break;
        default: return false;
    }
    if ((symbol == OPEN_BRACE || symbol == CLOSE_BRACE) && scanner->delimiters.size > 0) {
        return false;
    }
    advance(lexer);
    lexer->mark_end(lexer);
    lexer->result_symbol = symbol;
    if (symbol == OPEN_BRACKET || symbol == OPEN_PAREN || symbol == OPEN_BRACE) {
        if (scanner->bracket_depth < UINT16_MAX) {
            scanner->bracket_depth++;
        }
    } else if (scanner->bracket_depth > 0) {
        scanner->bracket_depth--;
    }
    return true;
}

// Whether a line can start with a keyword that never occurs between brackets.
// The letters exclude string prefixes, since reading the word consumes them.
static inline bool may_start_statement_keyword(int32_t c) {
    return c == 'a' || c == 'c' || c == 'd' || c == 'e' || c == 'g' || c == 'i' || c == 'n' || c == 'p' ||
           c == 'w';
}

// Reads a word and reports whether it is a keyword that starts a statement and
// can't occur between brackets, which shows that a bracket was left open.
static bool scan_statement_keyword(TSLexer *lexer) {
    static const char *const keywords[] = {"assert", "class",  "continue", "def",      "del",  "elif", "except",
                                           "global", "import", "nonlocal", "pass",     "while", "with"};
    char word[9];
    size_t length = 0;
    while (lexer->lookahead >= 'a' && lexer->lookahead <= 'z' && length < sizeof(word) - 1) {
        word[length++] = (char)lexer->lookahead;
        advance(lexer);
    }
    word[length] = '\0';
    int32_t c = lexer->lookahead;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c > 127) {
        return false;
    }
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        if (strcmp(word, keywords[i]) == 0) {
            return true;
        }
    }
    return false;
}

bool tree_sitter_python_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    Scanner *scanner = (Scanner *)payload;

    bool error_recovery_mode = valid_symbols[STRING_CONTENT] && valid_symbols[INDENT];
    // Only scans before the next token may rely on the flag, so that token
    // clears it.
    bool comments_keep_indent = scanner->comments_keep_indent && !valid_symbols[NEWLINE] && !error_recovery_mode;
    scanner->comments_keep_indent = false;
    bool within_brackets = scanner->bracket_depth > 0 || valid_symbols[CLOSE_BRACE] ||
                           valid_symbols[CLOSE_PAREN] || valid_symbols[CLOSE_BRACKET];

    bool advanced_once = false;
    if (valid_symbols[ESCAPE_INTERPOLATION] && scanner->delimiters.size > 0 &&
        (lexer->lookahead == '{' || lexer->lookahead == '}') && !error_recovery_mode) {
        Delimiter *delimiter = array_back(&scanner->delimiters);
        if (is_format(delimiter)) {
            lexer->mark_end(lexer);
            bool is_left_brace = lexer->lookahead == '{';
            advance(lexer);
            advanced_once = true;
            if ((lexer->lookahead == '{' && is_left_brace) || (lexer->lookahead == '}' && !is_left_brace)) {
                advance(lexer);
                lexer->mark_end(lexer);
                lexer->result_symbol = ESCAPE_INTERPOLATION;
                return true;
            }
            return false;
        }
    }

    if (valid_symbols[STRING_CONTENT] && scanner->delimiters.size > 0 && !error_recovery_mode) {
        Delimiter *delimiter = array_back(&scanner->delimiters);
        int32_t end_char = end_character(delimiter);
        bool has_content = advanced_once;
        while (lexer->lookahead) {
            if ((advanced_once || lexer->lookahead == '{' || lexer->lookahead == '}') && is_format(delimiter)) {
                lexer->mark_end(lexer);
                lexer->result_symbol = STRING_CONTENT;
                return has_content;
            }
            if (lexer->lookahead == '\\') {
                if (is_raw(delimiter)) {
                    // Step over the backslash.
                    advance(lexer);
                    // Step over any escaped quotes.
                    if (lexer->lookahead == end_character(delimiter) || lexer->lookahead == '\\') {
                        advance(lexer);
                    }
                    // Step over newlines
                    if (lexer->lookahead == '\r') {
                        advance(lexer);
                        if (lexer->lookahead == '\n') {
                            advance(lexer);
                        }
                    } else if (lexer->lookahead == '\n') {
                        advance(lexer);
                    }
                    continue;
                }
                if (is_bytes(delimiter)) {
                    lexer->mark_end(lexer);
                    advance(lexer);
                    if (lexer->lookahead == 'N' || lexer->lookahead == 'u' || lexer->lookahead == 'U') {
                        // In bytes string, \N{...}, \uXXXX and \UXXXXXXXX are
                        // not escape sequences
                        // https://docs.python.org/3/reference/lexical_analysis.html#string-and-bytes-literals
                        advance(lexer);
                    } else {
                        lexer->result_symbol = STRING_CONTENT;
                        return has_content;
                    }
                } else {
                    lexer->mark_end(lexer);
                    lexer->result_symbol = STRING_CONTENT;
                    return has_content;
                }
            } else if (lexer->lookahead == end_char) {
                if (is_triple(delimiter)) {
                    lexer->mark_end(lexer);
                    advance(lexer);
                    if (lexer->lookahead == end_char) {
                        advance(lexer);
                        if (lexer->lookahead == end_char) {
                            if (has_content) {
                                lexer->result_symbol = STRING_CONTENT;
                            } else {
                                advance(lexer);
                                lexer->mark_end(lexer);
                                array_pop(&scanner->delimiters);
                                lexer->result_symbol = STRING_END;
                                scanner->inside_interpolated_string = false;
                            }
                            return true;
                        }
                        lexer->mark_end(lexer);
                        lexer->result_symbol = STRING_CONTENT;
                        return true;
                    }
                    lexer->mark_end(lexer);
                    lexer->result_symbol = STRING_CONTENT;
                    return true;
                }
                if (has_content) {
                    lexer->result_symbol = STRING_CONTENT;
                } else {
                    advance(lexer);
                    array_pop(&scanner->delimiters);
                    lexer->result_symbol = STRING_END;
                    scanner->inside_interpolated_string = false;
                }
                lexer->mark_end(lexer);
                return true;

            } else if (lexer->lookahead == '\n' && has_content && !is_triple(delimiter)) {
                return false;
            }
            advance(lexer);
            has_content = true;
        }
    }

    lexer->mark_end(lexer);

    bool found_end_of_line = false;
    bool line_continuation_at_eof = false;
    bool skipped_extra = false;
    uint16_t indent_length = 0;
    // As in CPython, a line that starts with backslash continuations takes its
    // indentation from before the first of them, unless that is zero.
    uint16_t continuation_indent_length = 0;
    int32_t first_comment_indent_length = -1;
    bool read_past_comments = false;
    for (;;) {
        if (lexer->lookahead == '\n') {
            found_end_of_line = true;
            indent_length = 0;
            continuation_indent_length = 0;
            skip(lexer);
        } else if (lexer->lookahead == ' ') {
            indent_length++;
            skip(lexer);
        } else if (lexer->lookahead == '\r' || lexer->lookahead == '\f') {
            indent_length = 0;
            skip(lexer);
        } else if (lexer->lookahead == '\t') {
            indent_length = (indent_length / 8 + 1) * 8;
            skip(lexer);
        } else if (lexer->lookahead == '#' && (valid_symbols[INDENT] || valid_symbols[DEDENT] ||
                                               valid_symbols[NEWLINE] || valid_symbols[EXCEPT])) {
            // If we haven't found an EOL yet,
            // then this is a comment after an expression:
            //   foo = bar # comment
            // Just return, since we don't want to generate an indent/dedent
            // token.
            if (!found_end_of_line) {
                return false;
            }
            // An earlier scan read this run of comments and found that no
            // token comes before it.
            if (comments_keep_indent) {
                return false;
            }
            if (first_comment_indent_length == -1) {
                first_comment_indent_length = (int32_t)indent_length;
                // The remaining comments only matter for the indentation of
                // the next line of code. When no INDENT or DEDENT can follow,
                // stop here, so that a run of comments isn't rescanned from
                // each of its lines.
                bool indent_can_change =
                    scanner->indents.size > 0 &&
                    (valid_symbols[INDENT] ||
                     (first_comment_indent_length < (int32_t)*array_back(&scanner->indents) &&
                      !scanner->inside_interpolated_string));
                if (!indent_can_change) {
                    break;
                }
            }
            skipped_extra = true;
            read_past_comments = true;
            while (lexer->lookahead && lexer->lookahead != '\n') {
                skip(lexer);
            }
            skip(lexer);
            indent_length = 0;
            continuation_indent_length = 0;
        } else if (lexer->lookahead == '\\') {
            advance(lexer);
            if (lexer->lookahead == '\r') {
                advance(lexer);
            }
            if (lexer->eof(lexer)) {
                // A line continuation at the end of input has no new line for the
                // `line_continuation` token to match, so return it from here, after any
                // indent, dedent or new line. A comment or line continuation skipped before it
                // would end up inside the token, so leave those to the lexer first.
                line_continuation_at_eof = valid_symbols[LINE_CONTINUATION] && !skipped_extra;
                indent_length = 0;
                found_end_of_line = true;
                break;
            }
            if (lexer->lookahead == '\n') {
                skipped_extra = true;
                if (found_end_of_line && continuation_indent_length == 0) {
                    continuation_indent_length = indent_length;
                }
                skip(lexer);
            } else {
                return false;
            }
        } else if (lexer->eof(lexer)) {
            indent_length = 0;
            found_end_of_line = true;
            break;
        } else {
            if (continuation_indent_length > 0) {
                indent_length = continuation_indent_length;
            }
            break;
        }
    }

    bool next_tok_is_string_start =
        lexer->lookahead == '\"' || lexer->lookahead == '\'' || lexer->lookahead == '`';

    // A line between brackets that starts with a statement keyword shows that a
    // bracket was left open, so a dedent can recover the block structure.
    bool peeked_word = false;
    bool bracket_left_open = false;
    if (found_end_of_line && scanner->bracket_depth > 0 && first_comment_indent_length == -1 &&
        may_start_statement_keyword(lexer->lookahead)) {
        peeked_word = true;
        bracket_left_open = scan_statement_keyword(lexer);
    }

    if (found_end_of_line) {
        if (scanner->indents.size > 0) {
            uint16_t current_indent_length = *array_back(&scanner->indents);

            if (valid_symbols[INDENT] && !error_recovery_mode && indent_length > current_indent_length) {
                array_push(&scanner->indents, indent_length);
                lexer->result_symbol = INDENT;
                return true;
            }

            if ((valid_symbols[DEDENT] ||
                 (!valid_symbols[NEWLINE] && !(valid_symbols[STRING_START] && next_tok_is_string_start) &&
                  (!within_brackets || bracket_left_open))) &&
                indent_length < current_indent_length && !scanner->inside_interpolated_string &&

                // Wait to create a dedent token until we've consumed any
                // comments
                // whose indentation matches the current block.
                first_comment_indent_length < (int32_t)current_indent_length) {
                array_pop(&scanner->indents);
                if (bracket_left_open) {
                    scanner->bracket_depth = 0;
                }
                lexer->result_symbol = DEDENT;
                return true;
            }
        }

        if (valid_symbols[NEWLINE] && !error_recovery_mode) {
            lexer->result_symbol = NEWLINE;
            return true;
        }
    }

    // The comments ahead were read to the next line of code, which needs no
    // INDENT or DEDENT. Record that for the rest of the run.
    if (read_past_comments && valid_symbols[COMMENTS_KEEP_INDENT] && !error_recovery_mode) {
        scanner->comments_keep_indent = true;
        lexer->result_symbol = COMMENTS_KEEP_INDENT;
        return true;
    }

    // The word was read past the start of the next token.
    if (peeked_word) {
        return false;
    }

    if (line_continuation_at_eof) {
        lexer->mark_end(lexer);
        lexer->result_symbol = LINE_CONTINUATION;
        return true;
    }

    // A skipped comment or line continuation would be lost inside the token.
    if (!skipped_extra && first_comment_indent_length == -1 && scan_bracket(scanner, lexer)) {
        return true;
    }

    if (first_comment_indent_length == -1 && valid_symbols[STRING_START]) {
        Delimiter delimiter = new_delimiter();

        bool has_flags = false;
        while (lexer->lookahead) {
            if (lexer->lookahead == 'f' || lexer->lookahead == 'F' || lexer->lookahead == 't' ||
                lexer->lookahead == 'T') {
                set_format(&delimiter);
            } else if (lexer->lookahead == 'r' || lexer->lookahead == 'R') {
                set_raw(&delimiter);
            } else if (lexer->lookahead == 'b' || lexer->lookahead == 'B') {
                set_bytes(&delimiter);
            } else if (lexer->lookahead != 'u' && lexer->lookahead != 'U') {
                break;
            }
            has_flags = true;
            advance(lexer);
        }

        if (lexer->lookahead == '`') {
            set_end_character(&delimiter, '`');
            advance(lexer);
            lexer->mark_end(lexer);
        } else if (lexer->lookahead == '\'') {
            set_end_character(&delimiter, '\'');
            advance(lexer);
            lexer->mark_end(lexer);
            if (lexer->lookahead == '\'') {
                advance(lexer);
                if (lexer->lookahead == '\'') {
                    advance(lexer);
                    lexer->mark_end(lexer);
                    set_triple(&delimiter);
                }
            }
        } else if (lexer->lookahead == '"') {
            set_end_character(&delimiter, '"');
            advance(lexer);
            lexer->mark_end(lexer);
            if (lexer->lookahead == '"') {
                advance(lexer);
                if (lexer->lookahead == '"') {
                    advance(lexer);
                    lexer->mark_end(lexer);
                    set_triple(&delimiter);
                }
            }
        }

        if (end_character(&delimiter)) {
            array_push(&scanner->delimiters, delimiter);
            lexer->result_symbol = STRING_START;
            scanner->inside_interpolated_string = is_format(&delimiter);
            return true;
        }
        if (has_flags) {
            return false;
        }
    }

    return false;
}

unsigned tree_sitter_python_external_scanner_serialize(void *payload, char *buffer) {
    Scanner *scanner = (Scanner *)payload;

    size_t size = 0;

    buffer[size++] = (char)(scanner->inside_interpolated_string | (scanner->comments_keep_indent << 1));
    buffer[size++] = (char)(scanner->bracket_depth & 0xFF);
    buffer[size++] = (char)((scanner->bracket_depth >> 8) & 0xFF);

    size_t delimiter_count = scanner->delimiters.size;
    if (delimiter_count > UINT8_MAX) {
        delimiter_count = UINT8_MAX;
    }
    buffer[size++] = (char)delimiter_count;

    if (delimiter_count > 0) {
        memcpy(&buffer[size], scanner->delimiters.contents, delimiter_count);
    }
    size += delimiter_count;

    uint32_t iter = 1;
    for (; iter < scanner->indents.size && size + 2 <= TREE_SITTER_SERIALIZATION_BUFFER_SIZE; ++iter) {
        uint16_t indent_value = *array_get(&scanner->indents, iter);
        buffer[size++] = (char)(indent_value & 0xFF);
        buffer[size++] = (char)((indent_value >> 8) & 0xFF);
    }

    return size;
}

void tree_sitter_python_external_scanner_deserialize(void *payload, const char *buffer, unsigned length) {
    Scanner *scanner = (Scanner *)payload;

    // Runs before every token, so keep the arrays' memory.
    array_clear(&scanner->delimiters);
    array_clear(&scanner->indents);
    array_push(&scanner->indents, 0);
    scanner->inside_interpolated_string = false;
    scanner->comments_keep_indent = false;
    scanner->bracket_depth = 0;

    if (length > 0) {
        size_t size = 0;

        scanner->inside_interpolated_string = buffer[size] & 1;
        scanner->comments_keep_indent = (buffer[size] & 2) != 0;
        size++;
        scanner->bracket_depth = (uint16_t)((unsigned char)buffer[size] | ((unsigned char)buffer[size + 1] << 8));
        size += 2;

        size_t delimiter_count = (uint8_t)buffer[size++];
        if (delimiter_count > 0) {
            array_reserve(&scanner->delimiters, delimiter_count);
            scanner->delimiters.size = delimiter_count;
            memcpy(scanner->delimiters.contents, &buffer[size], delimiter_count);
            size += delimiter_count;
        }

        for (; size + 1 < length; size += 2) {
            uint16_t indent_value = (unsigned char)buffer[size] | ((unsigned char)buffer[size + 1] << 8);
            array_push(&scanner->indents, indent_value);
        }
    }
}

void *tree_sitter_python_external_scanner_create() {
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
    _Static_assert(sizeof(Delimiter) == sizeof(char), "");
#else
    assert(sizeof(Delimiter) == sizeof(char));
#endif
    Scanner *scanner = calloc(1, sizeof(Scanner));
    array_init(&scanner->indents);
    array_init(&scanner->delimiters);
    tree_sitter_python_external_scanner_deserialize(scanner, NULL, 0);
    return scanner;
}

void tree_sitter_python_external_scanner_destroy(void *payload) {
    Scanner *scanner = (Scanner *)payload;
    array_delete(&scanner->indents);
    array_delete(&scanner->delimiters);
    free(scanner);
}
