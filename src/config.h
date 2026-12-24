#ifndef ABGO_CONFIG_H
#define ABGO_CONFIG_H

#define TITLE_ID     "ABGO00187"
#define DATA_PATH    "ux0:data/abgo187"
#define FILES_PATH   DATA_PATH "/files"
#define CACHE_PATH   DATA_PATH "/cache"
#define EXTERN_PATH  DATA_PATH "/external"
#define LOG_PATH     DATA_PATH "/loader.log"

#define GAME_PATH    DATA_PATH "/game"   /* filled by the first-run installer */
#define LIB_PATH     GAME_PATH "/lib/armeabi-v7a"
#define ASSETS_PATH  GAME_PATH "/assets"

#define SCREEN_W 960
#define SCREEN_H 544

/* Load address of libABK.so */
#define LOAD_ADDR_ABK     0x9A000000

/* RAM left outside vitaGL's pool (thread stacks, kernel objects, misc). */
#define VGL_RAM_THRESHOLD (20 * 1024 * 1024)

#endif
