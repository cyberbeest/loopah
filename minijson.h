#ifndef MINIJSON_H
#define MINIJSON_H
/* A very small JSON reader, enough for Loopah's own session log. */
typedef struct JVal JVal;
JVal *json_parse(const char *text);                  /* NULL if the text is not valid JSON */
void json_free(JVal *v);
JVal *json_get(const JVal *obj, const char *key);    /* NULL if missing */
JVal *json_at(const JVal *arr, int i);
int json_len(const JVal *arr);                       /* number of items of an array (0 for anything else) */
const char *json_str(const JVal *v, const char *def);
double json_num(const JVal *v, double def);
int json_bool(const JVal *v, int def);
#endif
