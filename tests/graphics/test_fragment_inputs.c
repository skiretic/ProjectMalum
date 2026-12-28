#include <assert.h>
#include <stdio.h>
#include "../../drivers/v3d71/metal/compositor/fragment_inputs.h"

int main(void) {
    uint8_t config[40] = {0};
    assert(!fragment_requires_air(NULL, 0));
    const uint8_t shapes[] = {11, 18, 21};
    for (unsigned i = 0; i < sizeof(shapes); ++i) {
        config[0] = config[16] = shapes[i];
        config[36] = 0;
        assert(!fragment_requires_air(config, sizeof(config)));
        config[36] = 1;
        assert(!fragment_requires_air(config, 36));
        assert(fragment_requires_air(config, sizeof(config)));
        config[0] = 0;
        assert(!fragment_requires_air(config, sizeof(config)));
        config[36] = 2;
        assert(fragment_requires_air(config, sizeof(config)));
        config[16] = 20;
        assert(!fragment_requires_air(config, sizeof(config)));
    }
    /* what the built-in renderer cannot draw goes to the pipeline's own shader, instead of being left out */
    uint8_t one[40] = {[33] = 1, [34] = 3, [36] = 1};
    assert(!fragment_requires_air(one, sizeof(one)));
    one[34] = 26; /* plusD */
    assert(!fragment_requires_air(one, sizeof(one)));
    one[34] = 12; /* plusL: column titles, buttons, segments of controls */
    assert(fragment_requires_air(one, sizeof(one)));
    one[34] = 3, one[33] = 2;
    assert(fragment_requires_air(one, sizeof(one)));
    one[33] = 1, one[0] = 12; /* an input without a name in kImageInputs */
    assert(fragment_requires_air(one, sizeof(one)));
    one[0] = 0, one[36] = 2;
    assert(fragment_requires_air(one, sizeof(one)));
    one[33] = 5;
    assert(!fragment_requires_air(one, sizeof(one)));
    one[17] = 5; /* clamped */
    assert(!fragment_requires_air(one, sizeof(one)));
    one[17] = 3; /* the repeated middle of a control */
    assert(fragment_requires_air(one, sizeof(one)));
    one[17] = 0, one[1] = 1; /* a radial gradient */
    assert(fragment_requires_air(one, sizeof(one)));
    assert(rv_input_moves("Crd") && rv_input_moves("Ctl") && rv_input_moves("FmbCtl"));
    assert(!rv_input_moves("") && !rv_input_moves("Ccl_Isrc") && !rv_input_moves("M1") && !rv_input_moves("_IsrcCrd"));
    assert(!rv_input_moves("CclN3Oc3mtc4nlnlnlXq"));
    puts("PASS generic fragment routing for active image inputs");
}
