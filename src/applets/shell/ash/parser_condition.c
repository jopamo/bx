#include "applets/shell/ash/parser_internal.h"

static bool ash_condition_operand(struct ash_parser* parser, struct ash_token* operand) {
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL)
        return false;
    if (token->kind != ASH_TOKEN_WORD || ash_token_spelling(token, "]]")) {
        ash_parser_fail(parser, token->kind == ASH_TOKEN_EOF ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
                        token->location, "conditional operand expected");
        return false;
    }
    return ash_parser_take(parser, operand);
}

struct ash_conditional_parse {
    struct ash_parser* parser;
    unsigned nodes;
};

static struct ash_condition* ash_parse_condition_or(struct ash_conditional_parse*, unsigned);

static struct ash_condition* ash_condition_new(struct ash_conditional_parse* state,
                                               enum ash_condition_kind kind,
                                               struct ash_source_location location) {
    if (++state->nodes > 256u) {
        ash_parser_fail(state->parser, ASH_PARSER_ERROR, location, "conditional expression is too large");
        return NULL;
    }
    struct ash_condition* result = ash_condition_create(kind, location);
    if (result == NULL)
        ash_parser_fail(state->parser, ASH_PARSER_ERROR, location, "out of memory");
    return result;
}

static struct ash_condition* ash_condition_join(struct ash_conditional_parse* state,
                                                enum ash_condition_kind kind,
                                                struct ash_source_location location,
                                                struct ash_condition* left,
                                                struct ash_condition* right) {
    struct ash_condition* node = left != NULL &&
        (right != NULL || kind == ASH_CONDITION_NOT || kind == ASH_CONDITION_GROUP) ?
        ash_condition_new(state, kind, location) : NULL;
    if (node != NULL) {
        node->value.branches.left = left;
        node->value.branches.right = right;
    }
    else {
        ash_condition_destroy(left);
        ash_condition_destroy(right);
    }
    return node;
}

static bool ash_condition_binary_operator(const struct ash_token* token, enum ash_condition_binary_operator* op) {
    static const struct {
        const char* spelling;
        enum ash_condition_binary_operator op;
    } operators[] = {
        {"=", ASH_CONDITION_STRING_PATTERN}, {"==", ASH_CONDITION_STRING_PATTERN},
        {"!=", ASH_CONDITION_STRING_NOT_PATTERN}, {"=~", ASH_CONDITION_STRING_REGEX},
        {"-eq", ASH_CONDITION_ARITHMETIC_EQUAL}, {"-ne", ASH_CONDITION_ARITHMETIC_NOT_EQUAL},
        {"-lt", ASH_CONDITION_ARITHMETIC_LESS}, {"-le", ASH_CONDITION_ARITHMETIC_LESS_EQUAL},
        {"-gt", ASH_CONDITION_ARITHMETIC_GREATER}, {"-ge", ASH_CONDITION_ARITHMETIC_GREATER_EQUAL},
        {"-ef", ASH_CONDITION_FILE_SAME},
    };
    if (token == NULL)
        return false;
    if (token->kind == ASH_TOKEN_LESS || token->kind == ASH_TOKEN_GREAT) {
        *op = token->kind == ASH_TOKEN_LESS ? ASH_CONDITION_STRING_BEFORE : ASH_CONDITION_STRING_AFTER;
        return true;
    }
    for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++) {
        if (ash_token_spelling(token, operators[i].spelling)) {
            *op = operators[i].op;
            return true;
        }
    }
    return false;
}

static struct ash_condition* ash_parse_condition_atom(struct ash_conditional_parse* state, unsigned depth) {
    struct ash_parser* parser = state->parser;
    ash_parser_skip_newlines(parser);
    struct ash_token* token = ash_parser_peek(parser);
    if (token == NULL)
        return NULL;
    struct ash_source_location location = token->location;
    if (depth == 32u) {
        ash_parser_fail(parser, ASH_PARSER_ERROR, location, "conditional nesting limit reached");
        return NULL;
    }
    if (ash_token_spelling(token, "!")) {
        ash_parser_discard_token(parser);
        return ash_condition_join(state, ASH_CONDITION_NOT, location,
                                  ash_parse_condition_atom(state, depth + 1u), NULL);
    }
    if (token->kind == ASH_TOKEN_LPAREN) {
        ash_parser_discard_token(parser);
        struct ash_condition* nested = ash_parse_condition_or(state, depth + 1u);
        if (nested == NULL)
            return NULL;
        token = ash_parser_peek(parser);
        if (token == NULL || token->kind != ASH_TOKEN_RPAREN) {
            ash_parser_fail(parser, (token != NULL && token->kind == ASH_TOKEN_EOF) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR, location,
                            "')' expected in conditional");
            ash_condition_destroy(nested);
            return NULL;
        }
        ash_parser_discard_token(parser);
        return ash_condition_join(state, ASH_CONDITION_GROUP, location, nested, NULL);
    }

    enum ash_condition_unary_operator unary;
    if (ash_token_spelling(token, "-z"))
        unary = ASH_CONDITION_STRING_EMPTY;
    else if (ash_token_spelling(token, "-d"))
        unary = ASH_CONDITION_FILE_DIRECTORY;
    else if (ash_token_spelling(token, "-t"))
        unary = ASH_CONDITION_FILE_TERMINAL;
    else
        unary = ASH_CONDITION_STRING_NONEMPTY;
    if (unary != ASH_CONDITION_STRING_NONEMPTY || ash_token_spelling(token, "-n")) {
        ash_parser_discard_token(parser);
        struct ash_token operand;
        if (!ash_condition_operand(parser, &operand))
            return NULL;
        struct ash_condition* node = ash_condition_new(state, ASH_CONDITION_UNARY, location);
        if (node != NULL)
            (void)ash_condition_take_unary(node, unary, &operand.word);
        ash_token_destroy(&operand);
        return node;
    }

    struct ash_token left;
    if (!ash_condition_operand(parser, &left))
        return NULL;
    token = ash_parser_peek(parser);
    struct ash_condition* node = NULL;
    enum ash_condition_binary_operator binary;
    if (ash_condition_binary_operator(token, &binary)) {
        ash_parser_discard_token(parser);
        struct ash_token right;
        if (binary == ASH_CONDITION_STRING_REGEX)
            parser->operand_mode = ASH_LEX_REGEX_RHS;
        else if (binary == ASH_CONDITION_STRING_PATTERN || binary == ASH_CONDITION_STRING_NOT_PATTERN)
            parser->operand_mode = ASH_LEX_PATTERN_RHS;
        bool have_right = ash_condition_operand(parser, &right);
        parser->operand_mode = ASH_LEX_NORMAL;
        if (have_right) {
            node = ash_condition_new(state, ASH_CONDITION_BINARY, location);
            if (node != NULL)
                (void)ash_condition_take_binary(node, binary, &left.word, &right.word);
            ash_token_destroy(&right);
        }
    }
    else if (token != NULL) {
        node = ash_condition_new(state, ASH_CONDITION_WORD, location);
        if (node != NULL)
            (void)ash_condition_take_word(node, &left.word);
    }
    ash_token_destroy(&left);
    return node;
}

static struct ash_condition* ash_parse_condition_chain(struct ash_conditional_parse* state, unsigned depth,
                                                       bool conjunction) {
    struct ash_parser* parser = state->parser;
    struct ash_condition* left = conjunction ? ash_parse_condition_atom(state, depth) :
        ash_parse_condition_chain(state, depth, true);
    while (left != NULL) {
        ash_parser_skip_newlines(parser);
        struct ash_token* token = ash_parser_peek(parser);
        if (token == NULL || token->kind != (conjunction ? ASH_TOKEN_AND_IF : ASH_TOKEN_OR_IF))
            break;
        struct ash_source_location location = token->location;
        ash_parser_discard_token(parser);
        struct ash_condition* right = conjunction ? ash_parse_condition_atom(state, depth) :
            ash_parse_condition_chain(state, depth, true);
        left = ash_condition_join(state, conjunction ? ASH_CONDITION_AND : ASH_CONDITION_OR,
                                  location, left, right);
    }
    return left;
}

static struct ash_condition* ash_parse_condition_or(struct ash_conditional_parse* state, unsigned depth) {
    return ash_parse_condition_chain(state, depth, false);
}

struct ash_condition* ash_parse_condition(struct ash_parser* parser, struct ash_source_location location) {
    ash_parser_discard_token(parser);
    struct ash_condition* root = ash_parse_condition_or(&(struct ash_conditional_parse){.parser = parser}, 0);
    if (root == NULL)
        return NULL;
    struct ash_token* next = ash_parser_peek(parser);
    if (!ash_token_spelling(next, "]]")) {
        ash_parser_fail(parser, (next != NULL && next->kind == ASH_TOKEN_EOF) ? ASH_PARSER_INCOMPLETE : ASH_PARSER_ERROR,
                        next != NULL ? next->location : location, "unsupported conditional operator or missing ']]'");
        ash_condition_destroy(root);
        return NULL;
    }
    ash_parser_discard_token(parser);
    return root;
}
