/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Uses the installed core's actual ea_malloc, not a model of its list logic.
#include <ea_malloc.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint64_t ram[(8u*1024u*1024u)/sizeof(uint64_t)];
int main(void) {
    const size_t physical=sizeof(ram),dsi=2u*480u*800u*2u,gfx=480u*800u*2u,arena=5632u*1024u;
    malloc_addblock((uint8_t *)ram+dsi,physical-dsi);
    void *drawing=ea_malloc(gfx),*sdk=ea_malloc(arena+7u);
    assert(drawing && sdk);
    memset(drawing,0,gfx);memset(sdk,0,arena+7u);
    for(unsigned i=0;i<1000;++i) {
        void *probe=ea_malloc(256u*1024u);assert(probe);
        assert((uint8_t *)probe>=(uint8_t *)ram+dsi+gfx+arena);
        assert((uint8_t *)probe+256u*1024u<=(uint8_t *)ram+physical);
        memset(probe,0xa5,256u*1024u);ea_free(probe);
    }
    ea_free(sdk);ea_free(drawing);
    void *whole=ea_malloc(physical-dsi-128);assert(whole);ea_free(whole);
    puts("PASS actual ea_malloc: three-framebuffer/5.5 MiB arena headroom and repeated 256 KiB probe/free");
    return 0;
}
