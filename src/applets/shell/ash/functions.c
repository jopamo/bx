#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "applets/shell/ash/ast.h"
#include "applets/shell/ash/diagnostic.h"
#include "applets/shell/ash/functions.h"
#include "applets/shell/ash/shell_context.h"

/* Only this owner can destroy the tree. Execution borrows its syntax, not
 * command argv, scopes, expanded heredocs or descriptor transactions. */
struct ash_function_body {
    struct ash_ast* ast;
    struct ash_source_location definition_location;
    size_t references;
};

struct ash_function_body* ash_function_body_retain(const struct ash_function* function) {
    struct ash_function_body* body = function->body;
    assert(body->references != 0u);
    if (body->references == SIZE_MAX)
        return NULL;
    body->references++;
    return body;
}

const struct ash_ast* ash_function_body_ast(const struct ash_function_body* body) {
    return body->ast;
}

struct ash_source_location ash_function_body_location(const struct ash_function_body* body) {
    return body->definition_location;
}

void ash_function_body_release(struct ash_shell* shell, struct ash_function_body* body) {
    assert(body->references != 0u);
    if (--body->references == 0u) {
        ash_ast_destroy(body->ast);
        ash_source_identity_release(shell, body->definition_location.identity);
        free(body);
    }
}

const struct ash_function* ash_function_find(
    const struct ash_shell* shell,
    const char* name
) {
    for (const struct ash_function* function = shell->functions;
         function != NULL;
         function = function->next) {
        if (strcmp(function->name, name) == 0) {
            return function;
        }
    }
    return NULL;
}

static bool ash_function_location_valid(const struct ash_shell* shell, const struct ash_source_location* location) {
    return ash_source_location_valid(location) && location->identity != NULL && ash_source_identity_is_owned(shell, location->identity) &&
           location->identity->published && location->identity->reference_count != 0u && location->source == location->identity->name;
}

bool ash_functions_invariants(const struct ash_shell* shell) {
    if (shell == NULL) {
        return false;
    }
    const struct ash_function* slow = shell->functions;
    const struct ash_function* fast = shell->functions;
    while (fast != NULL && fast->next != NULL) {
        slow = slow->next;
        fast = fast->next->next;
        if (slow == fast) {
            return false;
        }
    }

    for (const struct ash_function* function = shell->functions;
         function != NULL;
         function = function->next) {
        if (function->name == NULL || function->name[0] == '\0' ||
            function->body == NULL || function->body->references == 0u || function->body->ast == NULL ||
            !ash_function_location_valid(shell, &function->body->definition_location)) {
            return false;
        }
        for (const struct ash_function* duplicate = function->next;
             duplicate != NULL;
             duplicate = duplicate->next) {
            if (strcmp(function->name, duplicate->name) == 0) {
                return false;
            }
        }
    }
    return true;
}

bool ash_function_define(
    struct ash_shell* shell,
    const char* name,
    const struct ash_ast* body,
    struct ash_source_location definition_location
) {
    if (shell == NULL || name == NULL || name[0] == '\0' ||
        body == NULL || !ash_function_location_valid(shell, &definition_location)) {
        return false;
    }
    assert(ash_functions_invariants(shell));
    if (!ash_source_identity_retain(definition_location.identity)) {
        ash_diag(shell, "source nesting overflow");
        return false;
    }
    struct ash_function_body* replacement = malloc(sizeof(*replacement));
    if (replacement == NULL || (replacement->ast = ash_ast_clone(body)) == NULL) {
        ash_diag_oom(shell);
        free(replacement);
        ash_source_identity_release(shell, definition_location.identity);
        return false;
    }
    replacement->definition_location = definition_location;
    replacement->references = 1u;

    for (struct ash_function* function = shell->functions;
         function != NULL;
         function = function->next) {
        if (strcmp(function->name, name) == 0) {
            struct ash_function_body* old = function->body;
            function->body = replacement;
            ash_function_body_release(shell, old);
            assert(ash_functions_invariants(shell));
            return true;
        }
    }

    struct ash_function* function = calloc(1u, sizeof(*function));
    char* name_copy = strdup(name);
    if (function == NULL || name_copy == NULL) {
        ash_diag_oom(shell);
        free(function);
        free(name_copy);
        ash_function_body_release(shell, replacement);
        return false;
    }
    function->name = name_copy;
    function->body = replacement;
    function->next = shell->functions;
    shell->functions = function;
    assert(ash_functions_invariants(shell));
    return true;
}

static void ash_function_destroy(struct ash_shell* shell, struct ash_function* function) {
    ash_function_body_release(shell, function->body);
    free(function->name);
    free(function);
}

void ash_function_unset(struct ash_shell* shell, const char* name) {
    struct ash_function** link = &shell->functions;
    while (*link != NULL) {
        struct ash_function* function = *link;
        if (strcmp(function->name, name) == 0) {
            *link = function->next;
            ash_function_destroy(shell, function);
            assert(ash_functions_invariants(shell));
            return;
        }
        link = &function->next;
    }
}

void ash_functions_destroy(struct ash_shell* shell) {
    while (shell->functions != NULL) {
        struct ash_function* function = shell->functions;
        shell->functions = function->next;
        ash_function_destroy(shell, function);
    }
    assert(ash_functions_invariants(shell));
}
