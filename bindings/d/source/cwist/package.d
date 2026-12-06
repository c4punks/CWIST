module cwist;

extern (C) @nogc nothrow:

struct cwist_app;
struct cwist_http_request;
struct cwist_http_response;
struct cwist_sstring;
struct cwist_http_header_node;

alias cwist_handler_func = void function(cwist_http_request* req, cwist_http_response* res);

cwist_app* cwist_app_create();
void cwist_app_destroy(cwist_app* app);
void cwist_app_get(cwist_app* app, const(char)* path, cwist_handler_func handler);
void cwist_app_post(cwist_app* app, const(char)* path, cwist_handler_func handler);
int cwist_app_listen(cwist_app* app, int port);

void cwist_sstring_assign(cwist_sstring* str, const(char)* data);
int cwist_http_header_add(cwist_http_header_node** head, const(char)* key, const(char)* value);
