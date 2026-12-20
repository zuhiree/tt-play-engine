/*
 * TT Play - small stand-in for libxkbregistry.
 *
 * Wine's Wayland display driver links against libxkbregistry only to look up the
 * names of keyboard layouts. The real library pulls in libxml2 and ICU (about
 * 35 MB). This stand-in answers "no layout list available", which Wine handles:
 * it keeps the keyboard map that the display server sends and uses the default
 * Windows layout. Written for TT Play; no code taken from libxkbcommon.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>

struct rxkb_context { int refcount; };
struct rxkb_layout;

__attribute__((visibility("default")))
struct rxkb_context *rxkb_context_new(int flags)
{
    struct rxkb_context *ctx = calloc(1, sizeof(*ctx));
    (void)flags;
    if (ctx) ctx->refcount = 1;
    return ctx;
}

__attribute__((visibility("default")))
bool rxkb_context_parse_default_ruleset(struct rxkb_context *ctx)
{
    return ctx != NULL;
}

__attribute__((visibility("default")))
struct rxkb_context *rxkb_context_ref(struct rxkb_context *ctx)
{
    if (ctx) ctx->refcount++;
    return ctx;
}

__attribute__((visibility("default")))
struct rxkb_context *rxkb_context_unref(struct rxkb_context *ctx)
{
    if (ctx && --ctx->refcount <= 0) free(ctx);
    return NULL;
}

__attribute__((visibility("default")))
struct rxkb_layout *rxkb_layout_first(struct rxkb_context *ctx)
{
    (void)ctx;
    return NULL;
}

__attribute__((visibility("default")))
struct rxkb_layout *rxkb_layout_next(struct rxkb_layout *layout)
{
    (void)layout;
    return NULL;
}

__attribute__((visibility("default")))
const char *rxkb_layout_get_name(struct rxkb_layout *layout)
{
    (void)layout;
    return NULL;
}

__attribute__((visibility("default")))
const char *rxkb_layout_get_variant(struct rxkb_layout *layout)
{
    (void)layout;
    return NULL;
}

__attribute__((visibility("default")))
const char *rxkb_layout_get_description(struct rxkb_layout *layout)
{
    (void)layout;
    return NULL;
}
