#ifndef BX_APPLETS_SHELL_ASH_PARSER_H
#define BX_APPLETS_SHELL_ASH_PARSER_H

#include <stddef.h>

#include "applets/shell/ash/ast.h"
#include "applets/shell/ash/lexer.h"

struct ash_alias;
struct ash_alias_table;

enum ash_parser_result {
    ASH_PARSER_COMPLETE = 0,
    ASH_PARSER_INCOMPLETE,
    ASH_PARSER_ERROR,
};

#define ASH_PARSER_INLINE_ALIAS_FRAMES 4u

struct ash_parser_alias_release {
    const struct ash_alias* alias;
    size_t offset;
};

struct ash_parser_alias_frame {
    struct ash_lexer lexer;
    struct ash_alias* alias;
    struct ash_source_location invocation_site;
    bool continue_alias;
    bool alias_active;
    size_t alias_length;
    char* owned_input;
    struct ash_parser_alias_release* releases;
    size_t release_count;
};

struct ash_here_document;

struct ash_parser_config {
    const struct ash_alias_table* aliases;
    struct ash_lexer_options lexer;
    bool extended_pipeline_negation;
    bool bash_command_keywords;
};

struct ash_parser {
    struct ash_lexer lexer;
    struct ash_token lookahead;
    bool has_lookahead;
    bool lookahead_alias_checked;
    enum ash_operand_lex_mode operand_mode;
    enum ash_parser_result result;
    bool complete_command_boundary;
    struct ash_source_location error_location;
    const char* error;
    const struct ash_alias_table* aliases;
    bool extended_pipeline_negation;
    bool bash_command_keywords;
    struct ash_parser_alias_frame* alias_frames;
    size_t alias_frame_count;
    size_t alias_frame_capacity;
    struct ash_parser_alias_frame
        inline_alias_frames[ASH_PARSER_INLINE_ALIAS_FRAMES];
    bool continue_alias;
    bool alias_comment_elided;
    /*
     * Borrowed AST-owned documents awaiting the next newline boundary.
     * Completed documents leave this queue before an AST is published.
     */
    struct ash_here_document** pending_here_documents;
    size_t pending_here_document_count;
    size_t pending_here_document_capacity;
};

void ash_parser_init(
    struct ash_parser* parser,
    const char* source_name,
    const char* input,
    size_t length
);
void ash_parser_init_at(
    struct ash_parser* parser,
    struct ash_source_location origin,
    const char* input,
    size_t length
);
void ash_parser_init_at_with_config(
    struct ash_parser* parser,
    struct ash_source_location origin,
    const char* input,
    size_t length,
    const struct ash_parser_config* config
);
void ash_parser_destroy(struct ash_parser* parser);
/* Physical invocation site of a token, including tokens supplied by aliases. */
struct ash_source_location ash_parser_token_site(const struct ash_parser* parser, const struct ash_token* token);
/* Publish one complete command without reading the next; NULL denotes EOF. */
enum ash_parser_result ash_parser_parse_complete_command(struct ash_parser* parser, struct ash_ast** command);
/* Clone an unbound boundary into unowned storage; input and source identity remain borrowed. */
bool ash_parser_clone_boundary(struct ash_parser* output, const struct ash_parser* source);
/* Keep the old input alive on failure; growth must preserve its newline-terminated prefix. */
bool ash_parser_extend_input(struct ash_parser* parser, const char* input, size_t length);
enum ash_parser_result ash_parser_parse_program(
    struct ash_parser* parser,
    struct ash_ast** program
);

#endif /* BX_APPLETS_SHELL_ASH_PARSER_H */
