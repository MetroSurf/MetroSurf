
#pragma once

#include <hb.h>
#include <hb-ot.h>

namespace WebCore {

bool isVariableFont(hb_face_t*);

hb_blob_t* createFontInstance(hb_face_t*, const hb_variation_t*, unsigned count);

}
