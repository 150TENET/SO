#ifndef PARSER_H
#define PARSER_H

#include "common.h"

int parse_command_tokens(int cmd_argc, char **cmd_argv, parsed_command_t commands[], int *num_commands);
int parse_redirection_token(const char *token, const char **op, const char **path_inline);
int parse_user_id(const char *value, int *user_id);
int tokenize_command_args(int cmd_argc, char **cmd_argv,
                          char *cmd_buf, size_t buf_len,
                          char **tokens, int max_tokens);

#endif