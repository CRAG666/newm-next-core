#include <dlfcn.h>
#include <lcms2.h>
#include <math.h>
#include <stdlib.h>
#include <wlr/util/log.h>

#include "wm/wm_icc.h"

/* Only loaded if there is an output with a profile */
#define FUNCTIONS(F) \
    F(cmsOpenProfileFromFile) F(cmsCreate_sRGBProfile) F(cmsCloseProfile) F(cmsCreateTransform) F(cmsDeleteTransform) F(cmsDoTransform) \
    F(cmsGetColorSpace) F(cmsReadTag) F(cmsEvalToneCurveFloat)

#define DECLARE(name) __typeof__(name)* name;
struct lcms { FUNCTIONS(DECLARE) };
#undef DECLARE

static uint32_t to_10_bits(float value){
    return lroundf(fminf(1.f, fmaxf(0.f, value)) * 1023.f);
}

static uint32_t* transform_grid(const struct lcms* lcms, cmsHPROFILE display, cmsHTRANSFORM transform){
    uint32_t* colors = malloc(WM_ICC_SIZE * WM_ICC_SIZE * WM_ICC_SIZE * sizeof(uint32_t));
    if(!colors) return NULL;
    /* The correction a calibration has been made with, usually loaded into the graphics card */
    cmsToneCurve* const* calibration = lcms->cmsReadTag(display, cmsSigVcgtTag);

    uint32_t* at = colors;
    for(int b=0; b<WM_ICC_SIZE; b++) for(int g=0; g<WM_ICC_SIZE; g++){
        float row[WM_ICC_SIZE][3];
        for(int r=0; r<WM_ICC_SIZE; r++){
            row[r][0] = r / (WM_ICC_SIZE - 1.f);
            row[r][1] = g / (WM_ICC_SIZE - 1.f);
            row[r][2] = b / (WM_ICC_SIZE - 1.f);
        }
        lcms->cmsDoTransform(transform, row, row, WM_ICC_SIZE);
        for(int r=0; r<WM_ICC_SIZE; r++){
            for(int c=0; calibration && c<3; c++) row[r][c] = lcms->cmsEvalToneCurveFloat(calibration[c], fminf(1.f, fmaxf(0.f, row[r][c])));
            *at++ = to_10_bits(row[r][0]) | to_10_bits(row[r][1]) << 10 | to_10_bits(row[r][2]) << 20;
        }
    }
    return colors;
}

uint32_t* wm_icc_load(const char* path){
    void* library = dlopen("liblcms2.so.2", RTLD_NOW);
    if(!library){
        wlr_log(WLR_ERROR, "Color profiles need lcms2: %s", dlerror());
        return NULL;
    }

    struct lcms lcms;
    bool complete = true;
#define LOAD(name) complete = (lcms.name = (__typeof__(name)*)dlsym(library, #name)) && complete;
    FUNCTIONS(LOAD)
#undef LOAD

    uint32_t* colors = NULL;
    cmsHPROFILE display = complete ? lcms.cmsOpenProfileFromFile(path, "r") : NULL;
    cmsHPROFILE srgb = display ? lcms.cmsCreate_sRGBProfile() : NULL;
    if(srgb && lcms.cmsGetColorSpace(display) == cmsSigRgbData){
        cmsHTRANSFORM transform = lcms.cmsCreateTransform(srgb, TYPE_RGB_FLT, display, TYPE_RGB_FLT, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_BLACKPOINTCOMPENSATION);
        if(transform){
            colors = transform_grid(&lcms, display, transform);
            lcms.cmsDeleteTransform(transform);
        }
    }
    if(srgb) lcms.cmsCloseProfile(srgb);
    if(display) lcms.cmsCloseProfile(display);
    dlclose(library);
    if(!colors) wlr_log(WLR_ERROR, "Not a color profile of a display: %s", path);
    return colors;
}
