// The speaker encoder is OPUS_APPLICATION_RESTRICTED_CELT and never runs SILK.
// Defining the entry points of lib/opus/silk/enc_API.c here keeps the linker
// from pulling the SILK encoder out of libopus.a, which runs from RAM. The
// decoder for the microphone is not affected. An encoder with any application
// that uses SILK fails in opus_encoder_create().
#include "silk/API.h"

opus_int silk_Get_Encoder_Size(opus_int *encSizeBytes, opus_int channels) {
    (void) channels;
    *encSizeBytes = 0;
    return SILK_NO_ERROR;
}

opus_int silk_InitEncoder(void *encState, int channels, int arch, silk_EncControlStruct *encStatus) {
    (void) encState; (void) channels; (void) arch; (void) encStatus;
    return SILK_ENC_INTERNAL_ERROR;
}

opus_int silk_Encode(void *encState, silk_EncControlStruct *encControl, const opus_res *samplesIn,
                     opus_int nSamplesIn, ec_enc *psRangeEnc, opus_int32 *nBytesOut,
                     const opus_int prefillFlag, int activity) {
    (void) encState; (void) encControl; (void) samplesIn; (void) nSamplesIn;
    (void) psRangeEnc; (void) nBytesOut; (void) prefillFlag; (void) activity;
    return SILK_ENC_INTERNAL_ERROR;
}
