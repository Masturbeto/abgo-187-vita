/* Java side of the game (FalsoJNI). Online services return nothing. */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <strings.h>
#include <dirent.h>

#include "FalsoJNI_Impl.h"
#include "FalsoJNI.h"
#include "config.h"
#include "util.h"

static const char *last_dir = FILES_PATH;

static jstring S(const char *s) { return jni->NewStringUTF(&jni, s ? s : ""); }
static jobject DUMMY = (jobject)0x0B1EC7;

/* --------------------------------------------------------------- files -- */
static jobject getFilesDir(jmethodID id, va_list a) { last_dir = FILES_PATH; return S(FILES_PATH); }
static jobject getCacheDir(jmethodID id, va_list a) { last_dir = CACHE_PATH; return S(CACHE_PATH); }
static jobject getExternalFilesDir(jmethodID id, va_list a) { last_dir = EXTERN_PATH; return S(EXTERN_PATH); }
static jobject getExternalStorageDirectory(jmethodID id, va_list a) { last_dir = EXTERN_PATH; return S(EXTERN_PATH); }
static jobject getAbsolutePath(jmethodID id, va_list a) { return S(last_dir); }
static jobject getStorageState(jmethodID id, va_list a) { return S("mounted"); }
static jobject getPathToFileCacheDirectory(jmethodID id, va_list a) { return S(CACHE_PATH "/"); }
static jboolean retTrue(jmethodID id, va_list a) { return JNI_TRUE; }
static jboolean retFalse(jmethodID id, va_list a) { return JNI_FALSE; }
static jlong freeSpace(jmethodID id, va_list a) { return 2LL * 1024 * 1024 * 1024; }

/* ------------------------------------------------------------- network -- */
/* Report WiFi as connected, otherwise the game stays on its "no connection" dialog */
static int net_log_count = 0;
static jboolean netYes(jmethodID id, va_list a) {
	/* 1.8.7 tries to download a content update when it thinks it is online ("Installing
	 * Update" -> "Download failed" -> black screen): offline */
	if (net_log_count < 5) { net_log_count++; L("Java: consulta de red (id %d) -> sin conexion (1.8.7)", (int)id); }
	return JNI_FALSE;
}
static jboolean netNo(jmethodID id, va_list a) {
	if (net_log_count < 40) { net_log_count++; L("Java: consulta de red (id %d) -> no", (int)id); }
	return JNI_FALSE;
}

/* --------------------------------------------------------- XGSActivity -- */
static jobject strEmpty(jmethodID id, va_list a) { return S(""); }
static jobject getUserID(jmethodID id, va_list a) { return S("vitauser"); }
static jobject getSharedObjectFilename(jmethodID id, va_list a) { return S(LIB_PATH "/libABK.so"); }
static jint getRingerMode(jmethodID id, va_list a) { return 2; }
static jint getMusicVolumeLevel(jmethodID id, va_list a) { return 10; }
static jint ret0i(jmethodID id, va_list a) { return 0; }
static jint retWidth(jmethodID id, va_list a) { return SCREEN_W; }
static jint retHeight(jmethodID id, va_list a) { return SCREEN_H; }
static jint retPPI(jmethodID id, va_list a) { return 220; }
static jint retAPI(jmethodID id, va_list a) { return 19; }
static void voidNop(jmethodID id, va_list a) { }
static jobject retDummy(jmethodID id, va_list a) { return DUMMY; }
static jobject retNull(jmethodID id, va_list a) { return NULL; }

static jobject GetPixelsPerInch(jmethodID id, va_list a) {
	JavaDynArray *arr = jda_alloc(2, FIELD_TYPE_FLOAT);
	float *f = (float *)arr->array;
	f[0] = 220.0f; f[1] = 220.0f;
	return arr;
}
static jobject gamepadGetName(jmethodID id, va_list a) { return S("PS Vita"); }
static jint gamepadGetAxisCount(jmethodID id, va_list a) { return 0; }
static jobject emptyIntArray(jmethodID id, va_list a) { return jda_alloc(0, FIELD_TYPE_INT); }
static jobject emptyFloatArray(jmethodID id, va_list a) { return jda_alloc(0, FIELD_TYPE_FLOAT); }

/* -------------------------------------------- AngryBirdsGoActivity etc -- */
static jfloat getBatteryLevel(jmethodID id, va_list a) { return 1.0f; }
static jobject getCountryCode(jmethodID id, va_list a) { return S("US"); }
static jobject getCurrencyCode(jmethodID id, va_list a) { return S("USD"); }
static jobject deviceId(jmethodID id, va_list a) { return S("vita0123456789ab"); }
static jobject locale(jmethodID id, va_list a) { return S("en_US"); }
static jobject getLanguage(jmethodID id, va_list a) { return S("en"); }
static jobject userAgent(jmethodID id, va_list a) { return S("Mozilla/5.0 (Linux; Android 4.4.2; PSVita)"); }
static jobject networkType(jmethodID id, va_list a) { return S("wifi"); }
#define PKG_NAME "com.rovio.angrybirdsgo"
#define PKG_VERSION "2.9.1"
#define PKG_VERSION_CODE 291
static jobject packageName(jmethodID id, va_list a) { return S(PKG_NAME); }
static jlong ret0l(jmethodID id, va_list a) { return 0; }
static jint densityGroup(jmethodID id, va_list a) { return 240; }
static jint configGroup(jmethodID id, va_list a) { return 2; }
static jint retCPUs(jmethodID id, va_list a) { return 3; }
static jobject uuid(jmethodID id, va_list a) { return S("2f1d6c3e-8a4b-4c5d-9e6f-0a1b2c3d4e5f"); }
static jobject tzUTC(jmethodID id, va_list a) { return S("UTC"); }

/* getExpansionFileName(String kind): path of the Google Play expansion file */
/* An expansion pack the engine can mount is an unencrypted XGS PAK: it starts with
 * "\x01KPX" (CXGSFileSystem_PAK::CPAKFile::Initialise) */
static int is_xgs_pak(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) return 0;
	unsigned char m[4] = { 0 };
	int ok = fread(m, 1, 4, f) == 4 && m[0] == 1 && m[1] == 'K' && m[2] == 'P' && m[3] == 'X';
	fclose(f);
	return ok;
}

/* Google Play's file name is "<kind>.<version>.com.rovio.angrybirdsgo.obb"; accept any
 * "<kind>.*.obb" (and "<kind>.obb") in the data folder */
static int find_obb(const char *kind, char *out, size_t n) {
	DIR *d = opendir(DATA_PATH);
	if (!d) return 0;
	struct dirent *e;
	size_t kl = strlen(kind);
	int found = 0;
	while (!found && (e = readdir(d))) {
		size_t l = strlen(e->d_name);
		if (l > kl + 4 && strncasecmp(e->d_name, kind, kl) == 0 && e->d_name[kl] == '.' &&
		    strcasecmp(e->d_name + l - 4, ".obb") == 0) {
			snprintf(out, n, "%s/%s", DATA_PATH, e->d_name);
			found = 1;
		}
	}
	closedir(d);
	return found;
}

static jobject getExpansionFileName(jmethodID id, va_list a) {
	jstring js = va_arg(a, jstring);
	const char *kind = js ? jni->GetStringUTFChars(&jni, js, NULL) : NULL;
	int patch = kind && strstr(kind, "patch");
	static char path[512];
	path[0] = 0;
	if (find_obb(patch ? "patch" : "main", path, sizeof(path))) {
		if (!is_xgs_pak(path)) {
			L("Java: %s no es un paquete XGS valido, se ignora", path);
			path[0] = 0;
		}
	} else if (!patch && is_xgs_pak(ASSETS_PATH "/data.save")) {
		snprintf(path, sizeof(path), "%s", ASSETS_PATH "/data.save");
	} else if (!patch) {
		L("Java: no hay OBB principal (main.*.obb en %s); data.save de esta APK no es un paquete XGS", DATA_PATH);
	}
	L("Java: getExpansionFileName(%s) -> %s", kind ? kind : "?", path[0] ? path : "(ninguno)");
	return S(path);
}

/* com/rovio/fusion/FileReader.readFile(String) -> byte[] */
static jobject readFile(jmethodID id, va_list a) {
	jstring js = va_arg(a, jstring);
	const char *name = js ? jni->GetStringUTFChars(&jni, js, NULL) : NULL;
	if (!name) return NULL;
	char path[512];
	FILE *f = fopen(name, "rb");
	if (!f) {
		snprintf(path, sizeof(path), "%s/%s", ASSETS_PATH, name[0] == '/' ? name + 1 : name);
		f = fopen(path, "rb");
	}
	if (!f) { L("Java: readFile(%s) -> no existe", name); return NULL; }
	fseek(f, 0, SEEK_END);
	long len = ftell(f);
	fseek(f, 0, SEEK_SET);
	JavaDynArray *arr = jda_alloc(len > 0 ? len : 0, FIELD_TYPE_BYTE);
	if (arr && len > 0) fread(arr->array, 1, len, f);
	fclose(f);
	L("Java: readFile(%s) -> %ld bytes", name, len);
	return arr;
}

NameToMethodID nameToMethodId[] = {
	{ 1,  "getFilesDir",                      METHOD_TYPE_OBJECT },
	{ 2,  "getCacheDir",                      METHOD_TYPE_OBJECT },
	{ 3,  "getExternalFilesDir",              METHOD_TYPE_OBJECT },
	{ 4,  "getExternalStorageDirectory",      METHOD_TYPE_OBJECT },
	{ 5,  "getAbsolutePath",                  METHOD_TYPE_OBJECT },
	{ 6,  "getPath",                          METHOD_TYPE_OBJECT },
	{ 7,  "getCanonicalPath",                 METHOD_TYPE_OBJECT },
	{ 8,  "getStorageState",                  METHOD_TYPE_OBJECT },
	{ 9,  "getExternalStorageState",          METHOD_TYPE_OBJECT },
	{ 10, "getPathToFileCacheDirectory",      METHOD_TYPE_OBJECT },
	{ 11, "exists",                           METHOD_TYPE_BOOLEAN },
	{ 12, "mkdirs",                           METHOD_TYPE_BOOLEAN },
	{ 13, "equals",                           METHOD_TYPE_BOOLEAN },
	{ 14, "getFreeSpace",                     METHOD_TYPE_LONG },
	{ 15, "getUsableSpace",                   METHOD_TYPE_LONG },
	{ 16, "xgsGetFreeInternalDataDiskSpace",  METHOD_TYPE_LONG },

	{ 20, "getUserID",                        METHOD_TYPE_OBJECT },
	{ 21, "getIntentDataUri",                 METHOD_TYPE_OBJECT },
	{ 22, "virtualKeyboardSetVisible",        METHOD_TYPE_VOID },
	{ 23, "viewUrl",                          METHOD_TYPE_VOID },
	{ 24, "getRingerMode",                    METHOD_TYPE_INT },
	{ 25, "isMusicActive",                    METHOD_TYPE_BOOLEAN },
	{ 26, "getMusicVolumeLevel",              METHOD_TYPE_INT },
	{ 27, "playSound",                        METHOD_TYPE_VOID },
	{ 28, "getRotationIndex",                 METHOD_TYPE_INT },
	{ 29, "setRotationManualLock",            METHOD_TYPE_VOID },
	{ 30, "getDeviceWidth",                   METHOD_TYPE_INT },
	{ 31, "getDeviceHeight",                  METHOD_TYPE_INT },
	{ 32, "getConfiguration",                 METHOD_TYPE_OBJECT },
	{ 33, "lockOrientationIfAutoRotationIsOff", METHOD_TYPE_VOID },
	{ 34, "xgsGetRequestedOrientation",       METHOD_TYPE_INT },
	{ 35, "getExpansionFileName",             METHOD_TYPE_OBJECT },
	{ 36, "getSharedObjectFilename",          METHOD_TYPE_OBJECT },
	{ 37, "getDebugSharedObjectSha1Digest",   METHOD_TYPE_OBJECT },
	{ 38, "gamepadGetName",                   METHOD_TYPE_OBJECT },
	{ 39, "gamepadGetAxisCount",              METHOD_TYPE_INT },
	{ 40, "gamepadGetAxisIndices",            METHOD_TYPE_OBJECT },
	{ 41, "gamepadGetAxisMinValues",          METHOD_TYPE_OBJECT },
	{ 42, "gamepadGetAxisMaxValues",          METHOD_TYPE_OBJECT },
	{ 43, "GetPixelsPerInch",                 METHOD_TYPE_OBJECT },
	{ 44, "SetKeepScreenOn",                  METHOD_TYPE_VOID },
	{ 45, "release",                          METHOD_TYPE_VOID },

	{ 50, "getDeviceIDForChromecast",         METHOD_TYPE_OBJECT },
	{ 51, "getDeviceSDKVersionForChromecast", METHOD_TYPE_INT },
	{ 52, "getGoogleServicesVersionForChromecast", METHOD_TYPE_INT },
	{ 53, "doGetDeviceIDForPushNotification", METHOD_TYPE_OBJECT },
	{ 54, "startFacebookPhotoUpload",         METHOD_TYPE_VOID },
	{ 55, "doNotificationAddUpdate",          METHOD_TYPE_VOID },
	{ 56, "doNotificationCancel",             METHOD_TYPE_VOID },
	{ 57, "doNotificationCancelAll",          METHOD_TYPE_VOID },
	{ 58, "getInstance",                      METHOD_TYPE_OBJECT },
	{ 59, "ResetChromecast",                  METHOD_TYPE_VOID },
	{ 60, "StartChromecast",                  METHOD_TYPE_VOID },
	{ 61, "StopChromecast",                   METHOD_TYPE_VOID },
	{ 62, "StartCast",                        METHOD_TYPE_VOID },
	{ 63, "StopCast",                         METHOD_TYPE_VOID },
	{ 64, "isMobileConnectionFast",           METHOD_TYPE_BOOLEAN },
	{ 65, "getBatteryLevel",                  METHOD_TYPE_FLOAT },
	{ 66, "getCountryCode",                   METHOD_TYPE_OBJECT },
	{ 67, "getCurrencyCode",                  METHOD_TYPE_OBJECT },

	{ 70, "getPPI",                           METHOD_TYPE_INT },
	{ 71, "getDisplayWidth",                  METHOD_TYPE_INT },
	{ 72, "getDisplayHeight",                 METHOD_TYPE_INT },
	{ 73, "getDisplayDensityGroup",           METHOD_TYPE_INT },
	{ 74, "getDisplayConfigurationGroup",     METHOD_TYPE_INT },
	{ 75, "hasSystemFeature",                 METHOD_TYPE_BOOLEAN },
	{ 76, "getUniqueId",                      METHOD_TYPE_OBJECT },
	{ 77, "deviceLocale",                     METHOD_TYPE_OBJECT },
	{ 78, "systemLocale",                     METHOD_TYPE_OBJECT },
	{ 79, "getLocalDateAndTime",              METHOD_TYPE_OBJECT },
	{ 80, "getAndroidId",                     METHOD_TYPE_OBJECT },
	{ 81, "advertisingId",                    METHOD_TYPE_OBJECT },
	{ 82, "advertisingTrackingEnabled",       METHOD_TYPE_BOOLEAN },
	{ 83, "userAgentString",                  METHOD_TYPE_OBJECT },
	{ 84, "networkType",                      METHOD_TYPE_OBJECT },
	{ 85, "getViewWidth",                     METHOD_TYPE_INT },
	{ 86, "getViewHeight",                    METHOD_TYPE_INT },
	{ 87, "getCarrierName",                   METHOD_TYPE_OBJECT },
	{ 88, "getInstallTime",                   METHOD_TYPE_LONG },
	{ 89, "getUpdateTime",                    METHOD_TYPE_LONG },
	{ 90, "getInstallSource",                 METHOD_TYPE_OBJECT },
	{ 91, "queryNewPlayReferrer",             METHOD_TYPE_BOOLEAN },
	{ 92, "getActivity",                      METHOD_TYPE_OBJECT },
	{ 93, "getAPILevel",                      METHOD_TYPE_INT },
	{ 94, "getConnectivityManager",           METHOD_TYPE_OBJECT },
	{ 95, "runAppThreadRunnables",            METHOD_TYPE_VOID },
	{ 96, "Debug",                            METHOD_TYPE_VOID },
	{ 97, "getPackageName",                   METHOD_TYPE_OBJECT },
	{ 98, "getPackageManager",                METHOD_TYPE_OBJECT },
	{ 99, "getPackageInfo",                   METHOD_TYPE_OBJECT },
	{ 100, "getApplicationInfo",              METHOD_TYPE_OBJECT },
	{ 101, "getClassLoader",                  METHOD_TYPE_OBJECT },
	{ 102, "getLanguage",                     METHOD_TYPE_OBJECT },
	{ 103, "getCountry",                      METHOD_TYPE_OBJECT },
	{ 104, "getDefault",                      METHOD_TYPE_OBJECT },
	{ 105, "toString",                        METHOD_TYPE_OBJECT },
	{ 106, "getSystemService",                METHOD_TYPE_OBJECT },
	{ 107, "getAssets",                       METHOD_TYPE_OBJECT },
	{ 108, "moveTaskToBack",                  METHOD_TYPE_BOOLEAN },
	{ 109, "isActiveNetworkConnected",        METHOD_TYPE_BOOLEAN },
	{ 110, "isActiveNetworkAvailable",        METHOD_TYPE_BOOLEAN },
	{ 111, "isActiveNetworkRoaming",          METHOD_TYPE_BOOLEAN },
	{ 112, "getWifiEnabled",                  METHOD_TYPE_BOOLEAN },
	{ 113, "getMobileDataEnabled",            METHOD_TYPE_BOOLEAN },
	{ 114, "getRuntime",                      METHOD_TYPE_OBJECT },
	{ 115, "availableProcessors",             METHOD_TYPE_INT },
	{ 116, "randomUUID",                      METHOD_TYPE_OBJECT },
	{ 117, "getAgentVersion",                 METHOD_TYPE_INT },
	{ 118, "getRawOffset",                    METHOD_TYPE_INT },
	{ 119, "getID",                           METHOD_TYPE_OBJECT },
	{ 120, "getDSTSavings",                   METHOD_TYPE_INT },
	{ 121, "inDaylightTime",                  METHOD_TYPE_BOOLEAN },
	{ 122, "useDaylightTime",                 METHOD_TYPE_BOOLEAN },
	{ 123, "getOffset",                       METHOD_TYPE_INT },
	{ 124, "getDisplayName",                  METHOD_TYPE_OBJECT },
	{ 125, "runGLThreadRunnables",            METHOD_TYPE_VOID },
	{ 126, "readFile",                        METHOD_TYPE_OBJECT },
};

MethodsBoolean methodsBoolean[] = {
	{ 11, retTrue }, { 12, retTrue }, { 13, retTrue },
	{ 25, retFalse }, { 64, retFalse }, { 75, retFalse }, { 82, retFalse }, { 91, retFalse },
	{ 108, retFalse }, { 109, netYes }, { 110, netYes }, { 111, netNo }, { 112, netYes }, { 113, netNo },
	{ 121, retFalse }, { 122, retFalse },
};
MethodsByte methodsByte[] = {};
MethodsChar methodsChar[] = {};
MethodsDouble methodsDouble[] = {};
MethodsFloat methodsFloat[] = { { 65, getBatteryLevel } };
MethodsInt methodsInt[] = {
	{ 24, getRingerMode }, { 26, getMusicVolumeLevel }, { 28, ret0i }, { 30, retWidth }, { 31, retHeight },
	{ 34, ret0i }, { 39, gamepadGetAxisCount }, { 51, retAPI }, { 52, ret0i },
	{ 70, retPPI }, { 71, retWidth }, { 72, retHeight }, { 73, densityGroup }, { 74, configGroup },
	{ 85, retWidth }, { 86, retHeight }, { 93, retAPI }, { 115, retCPUs }, { 117, ret0i },
	{ 118, ret0i }, { 120, ret0i }, { 123, ret0i },
};
MethodsLong methodsLong[] = { { 14, freeSpace }, { 15, freeSpace }, { 16, freeSpace }, { 88, ret0l }, { 89, ret0l } };
MethodsObject methodsObject[] = {
	{ 1, getFilesDir }, { 2, getCacheDir }, { 3, getExternalFilesDir }, { 4, getExternalStorageDirectory },
	{ 5, getAbsolutePath }, { 6, getAbsolutePath }, { 7, getAbsolutePath },
	{ 8, getStorageState }, { 9, getStorageState }, { 10, getPathToFileCacheDirectory },
	{ 20, getUserID }, { 21, strEmpty }, { 32, retDummy }, { 35, getExpansionFileName }, { 36, getSharedObjectFilename },
	{ 37, strEmpty }, { 38, gamepadGetName }, { 40, emptyIntArray }, { 41, emptyFloatArray }, { 42, emptyFloatArray },
	{ 43, GetPixelsPerInch },
	{ 50, deviceId }, { 53, strEmpty }, { 58, retDummy }, { 66, getCountryCode }, { 67, getCurrencyCode },
	{ 76, deviceId }, { 77, locale }, { 78, locale }, { 79, strEmpty }, { 80, deviceId }, { 81, strEmpty },
	{ 83, userAgent }, { 84, networkType }, { 87, strEmpty }, { 90, strEmpty },
	{ 92, retDummy }, { 94, retDummy }, { 97, packageName }, { 127, packageName }, { 98, retDummy }, { 99, retDummy }, { 100, retDummy },
	{ 101, retDummy }, { 102, getLanguage }, { 103, getCountryCode }, { 104, retDummy }, { 105, locale },
	{ 106, retDummy }, { 107, retDummy }, { 114, retDummy }, { 116, uuid }, { 119, tzUTC }, { 124, tzUTC }, { 126, readFile },
};
MethodsShort methodsShort[] = {};
MethodsVoid methodsVoid[] = {
	{ 22, voidNop }, { 23, voidNop }, { 27, voidNop }, { 29, voidNop }, { 33, voidNop }, { 44, voidNop }, { 45, voidNop },
	{ 54, voidNop }, { 55, voidNop }, { 56, voidNop }, { 57, voidNop }, { 59, voidNop }, { 60, voidNop },
	{ 61, voidNop }, { 62, voidNop }, { 63, voidNop }, { 95, voidNop }, { 96, voidNop }, { 125, voidNop },
};

/* -------------------------------------------------------------- fields -- */
NameToFieldID nameToFieldId[] = {
	{ 1,  "SDK_INT",          FIELD_TYPE_INT },
	{ 2,  "orientation",      FIELD_TYPE_INT },
	{ 3,  "screenLayout",     FIELD_TYPE_INT },
	{ 4,  "densityDpi",       FIELD_TYPE_INT },
	{ 5,  "screenWidthDp",    FIELD_TYPE_INT },
	{ 6,  "screenHeightDp",   FIELD_TYPE_INT },
	{ 7,  "versionCode",      FIELD_TYPE_INT },
	{ 8,  "smallestScreenWidthDp", FIELD_TYPE_INT },
	{ 9,  "keyboard",         FIELD_TYPE_INT },
	{ 10, "touchscreen",      FIELD_TYPE_INT },
	{ 20, "MEDIA_MOUNTED",    FIELD_TYPE_OBJECT },
	{ 21, "MODEL",            FIELD_TYPE_OBJECT },
	{ 22, "MANUFACTURER",     FIELD_TYPE_OBJECT },
	{ 23, "BRAND",            FIELD_TYPE_OBJECT },
	{ 24, "DEVICE",           FIELD_TYPE_OBJECT },
	{ 25, "PRODUCT",          FIELD_TYPE_OBJECT },
	{ 26, "RELEASE",          FIELD_TYPE_OBJECT },
	{ 27, "versionName",      FIELD_TYPE_OBJECT },
	{ 28, "nativeLibraryDir", FIELD_TYPE_OBJECT },
	{ 29, "sourceDir",        FIELD_TYPE_OBJECT },
	{ 30, "publicSourceDir",  FIELD_TYPE_OBJECT },
	{ 31, "dataDir",          FIELD_TYPE_OBJECT },
	{ 32, "packageName",      FIELD_TYPE_OBJECT },
	{ 33, "HARDWARE",         FIELD_TYPE_OBJECT },
	{ 34, "CPU_ABI",          FIELD_TYPE_OBJECT },
	{ 35, "FINGERPRINT",      FIELD_TYPE_OBJECT },
	{ 36, "CODENAME",         FIELD_TYPE_OBJECT },
	{ 37, "INCREMENTAL",      FIELD_TYPE_OBJECT },
	{ 38, "BOARD",            FIELD_TYPE_OBJECT },
	{ 39, "BOOTLOADER",       FIELD_TYPE_OBJECT },
	{ 40, "CPU_ABI2",         FIELD_TYPE_OBJECT },
	{ 41, "DISPLAY",          FIELD_TYPE_OBJECT },
	{ 42, "HOST",             FIELD_TYPE_OBJECT },
	{ 43, "ID",               FIELD_TYPE_OBJECT },
	{ 44, "SERIAL",           FIELD_TYPE_OBJECT },
	{ 45, "TAGS",             FIELD_TYPE_OBJECT },
	{ 46, "TYPE",             FIELD_TYPE_OBJECT },
	{ 47, "USER",             FIELD_TYPE_OBJECT },
	{ 50, "ROTATION_0",       FIELD_TYPE_INT },
	{ 51, "ROTATION_90",      FIELD_TYPE_INT },
	{ 52, "ROTATION_180",     FIELD_TYPE_INT },
	{ 53, "ROTATION_270",     FIELD_TYPE_INT },
	{ 54, "TIME",             FIELD_TYPE_LONG },
};

FieldsBoolean fieldsBoolean[] = {};
FieldsByte fieldsByte[] = {};
FieldsChar fieldsChar[] = {};
FieldsDouble fieldsDouble[] = {};
FieldsFloat fieldsFloat[] = {};
FieldsInt fieldsInt[] = {
	{ 1, 19 }, { 2, 2 }, { 3, 0x13 }, { 4, 220 }, { 5, 698 }, { 6, 395 }, { 7, PKG_VERSION_CODE }, { 8, 395 }, { 9, 1 }, { 10, 3 },
	{ 50, 0 }, { 51, 1 }, { 52, 2 }, { 53, 3 },
};
FieldsObject fieldsObject[] = {
	{ 20, NULL }, { 21, NULL }, { 22, NULL }, { 23, NULL }, { 24, NULL }, { 25, NULL }, { 26, NULL },
	{ 27, NULL }, { 28, NULL }, { 29, NULL }, { 30, NULL }, { 31, NULL }, { 32, NULL }, { 33, NULL },
	{ 34, NULL }, { 35, NULL }, { 36, NULL }, { 37, NULL }, { 38, NULL }, { 39, NULL }, { 40, NULL },
	{ 41, NULL }, { 42, NULL }, { 43, NULL }, { 44, NULL }, { 45, NULL }, { 46, NULL }, { 47, NULL },
};
FieldsLong fieldsLong[] = { { 54, 1385000000000LL } };
FieldsShort fieldsShort[] = {};

__FALSOJNI_IMPL_CONTAINER_SIZES

static void set_field(int id, const char *s) {
	for (unsigned i = 0; i < sizeof(fieldsObject) / sizeof(fieldsObject[0]); i++)
		if (fieldsObject[i].id == id)
			fieldsObject[i].value = S(s);
}

void java_init(void) {
	set_field(20, "mounted");
	set_field(21, "GT-I9100");
	set_field(22, "samsung");
	set_field(23, "samsung");
	set_field(24, "GT-I9100");
	set_field(25, "GT-I9100");
	set_field(26, "4.4.2");
	set_field(27, PKG_VERSION);
	set_field(28, LIB_PATH);
	set_field(29, GAME_PATH "/original.apk");
	set_field(30, GAME_PATH "/original.apk");
	set_field(31, DATA_PATH);
	set_field(32, PKG_NAME);
	set_field(33, "vita");
	set_field(34, "armeabi-v7a");
	set_field(35, "Sony/vita/vita:4.4.2/KOT49H/1:user/release-keys");
	set_field(36, "REL"); set_field(37, "1"); set_field(38, "vita"); set_field(39, "unknown");
	set_field(40, "armeabi"); set_field(41, "KOT49H"); set_field(42, "vita"); set_field(43, "KOT49H");
	set_field(44, "0123456789"); set_field(45, "release-keys"); set_field(46, "user"); set_field(47, "vita");
}
