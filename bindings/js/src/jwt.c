/**
 * @file jwt.c
 * @brief JSON Web Tokens.
 */
#include "util.h"

typedef enum { HS256, ES256, RS256, EDDSA } algorithm;

/* signJwt(algorithm, payload, key, kid, expSeconds) -> token, or null. kid is
 * empty for none, and lib/jwt.js allows one only for ES256 and EdDSA. */
static napi_value sign_jwt(napi_env env, napi_callback_info info) {
    napi_value argv[5], out = NULL;
    int32_t alg = 0;
    int64_t seconds = 0;
    if (!get_args(env, info, 5, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &alg));
    NAPI_OK(env, napi_get_value_int64(env, argv[4], &seconds));
    char *payload = get_text(env, argv[1]);
    char *key = payload ? get_text(env, argv[2]) : NULL;
    char *kid = key ? get_text(env, argv[3]) : NULL;
    if (kid) {
        const char *id = kid[0] ? kid : NULL;
        char *token = NULL;
        switch ((algorithm)alg) {
            case HS256: token = cwist_jwt_sign(payload, key, (long)seconds); break;
            case ES256: token = cwist_jwt_sign_es256(payload, key, id, (long)seconds); break;
            case RS256: token = cwist_jwt_sign_rs256(payload, key, (long)seconds); break;
            case EDDSA: token = cwist_jwt_sign_ed25519(payload, key, id, (long)seconds); break;
        }
        if (token) {
            napi_create_string_utf8(env, token, NAPI_AUTO_LENGTH, &out);
        } else {
            napi_get_null(env, &out);
        }
        cwist_free(token);
    }
    free(kid);
    free(key);
    free(payload);
    return out;
}

/* verifyJwt(algorithm, token, key, leeway, issuer, audience, subject) -> the
 * payload as JSON, or null. An empty issuer, audience or subject is not checked.
 * lib/jwt.js allows no leeway for RS256. */
static napi_value verify_jwt(napi_env env, napi_callback_info info) {
    enum { TOKEN, KEY, ISSUER, AUDIENCE, SUBJECT, TEXTS };
    static const int position[TEXTS] = {1, 2, 4, 5, 6};
    napi_value argv[7], out = NULL;
    char *text[TEXTS] = {0};
    int32_t alg = 0, leeway = 0;
    if (!get_args(env, info, 7, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &alg));
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &leeway));
    bool ok = true;
    for (int i = 0; ok && i < TEXTS; i++) {
        text[i] = get_text(env, argv[position[i]]);
        ok = text[i] != NULL;
    }
    if (ok) {
        const char *token = text[TOKEN], *key = text[KEY];
        cwist_jwt_claims *claims = NULL;
        switch ((algorithm)alg) {
            case HS256: claims = cwist_jwt_verify_with_leeway(token, key, leeway); break;
            case ES256: claims = cwist_jwt_verify_es256_with_leeway(token, key, leeway); break;
            case RS256: claims = cwist_jwt_verify_rs256(token, key); break;
            case EDDSA: claims = cwist_jwt_verify_ed25519_with_leeway(token, key, leeway); break;
        }
        char *json = NULL;
        if (claims && cwist_jwt_claims_check(claims, text[ISSUER][0] ? text[ISSUER] : NULL,
                                             text[AUDIENCE][0] ? text[AUDIENCE] : NULL,
                                             text[SUBJECT][0] ? text[SUBJECT] : NULL)) {
            json = cJSON_PrintUnformatted(cwist_jwt_claims_json(claims));
            if (!json) throw_error(env, "cwist: out of memory");
        }
        if (json) {
            napi_create_string_utf8(env, json, NAPI_AUTO_LENGTH, &out);
        } else {
            napi_get_null(env, &out);
        }
        cJSON_free(json);
        cwist_jwt_claims_destroy(claims);
    }
    for (int i = 0; i < TEXTS; i++) free(text[i]);
    return out;
}

bool register_jwt(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"signJwt", NULL, sign_jwt, NULL, NULL, NULL, napi_enumerable, NULL},
        {"verifyJwt", NULL, verify_jwt, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
