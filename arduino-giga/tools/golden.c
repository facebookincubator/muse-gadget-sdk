/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "../third_party/sdk_avatar/muse_avatar_render.h"
#include "../third_party/sdk_avatar/avatar_cache.h"
#include <stdio.h>
#include <stdlib.h>
int main(int argc,char **argv) {
    if(argc!=4)return 2;
    int w=atoi(argv[2]),h=atoi(argv[3]);if(w<1 || h<1 || w>466 || h>466)return 2;
    size_t n=(size_t)w*h*3;FILE *f=fopen(argv[1],"rb");if(!f)return 2;
    unsigned char *data=malloc(n);uint16_t *canvas=malloc(480u*480u*2),*native=malloc(480u*480u*2);
    if(!data || !canvas || !native)return 2;
    if(fread(data,1,n,f)!=n || fgetc(f)!=EOF)return 2;
    fclose(f);
    muse_avatar_pixels_t image={(const uint16_t *)data,w,h};muse_avatar_transform_t t={1000,1000,0,MUSE_AVATAR_BILINEAR};
    if(!muse_avatar_blit_alpha_transform(&image,data+(size_t)w*h*2,480,&t,0x0863,canvas,480,0,479,0,479))return 1;
    for(int y=0;y<480;y++)for(int x=0;x<480;x++)native[x*480+479-y]=canvas[y*480+x];
    printf("{\"native_crc\":%u,\"row_major_crc\":%u}\n",avatar_cache_crc(native,480u*480u*2),avatar_cache_crc(canvas,480u*480u*2));
    free(native);free(canvas);free(data);return 0;
}
