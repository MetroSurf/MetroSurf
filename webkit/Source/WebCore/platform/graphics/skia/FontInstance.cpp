#if !defined(FONT_INSTANCE_TEST)
#include "config.h"
#endif
#include "FontInstance.h"

#include <hb-subset.h>

namespace WebCore {

bool isVariableFont(hb_face_t* face)
{
    return hb_ot_var_has_data(face) && hb_ot_var_get_axis_count(face);
}

hb_blob_t* createFontInstance(hb_face_t* face, const hb_variation_t* positions, unsigned count)
{
    auto* input = hb_subset_input_create_or_fail();
    if (!input)
        return nullptr;

    hb_subset_input_keep_everything(input);
    hb_subset_input_set_flags(input, hb_subset_input_get_flags(input) | HB_SUBSET_FLAGS_RETAIN_GIDS | HB_SUBSET_FLAGS_NO_HINTING | HB_SUBSET_FLAGS_DOWNGRADE_CFF2);
    auto* dropped = hb_subset_input_set(input, HB_SUBSET_SETS_DROP_TABLE_TAG);
    hb_set_add(dropped, HB_TAG('S', 'T', 'A', 'T'));
    hb_set_add(dropped, HB_TAG('D', 'S', 'I', 'G'));

    hb_subset_input_pin_all_axes_to_default(input, face);
    for (unsigned i = 0; i < count; ++i)
        hb_subset_input_pin_axis_location(input, face, positions[i].tag, positions[i].value);

    auto* instance = hb_subset_or_fail(face, input);
    hb_subset_input_destroy(input);
    if (!instance)
        return nullptr;
    auto* blob = hb_face_reference_blob(instance);
    hb_face_destroy(instance);
    if (!hb_blob_get_length(blob)) {
        hb_blob_destroy(blob);
        return nullptr;
    }
    return blob;
}

}
