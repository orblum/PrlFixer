// Rebuilds H.264 SPS/PPS NAL units (Annex-B, with start codes) from the
// DXVA picture parameters the application hands to the "hardware" decoder.
// With DXVA short-slice format the slice NALs arrive intact, so SPS+PPS are
// the only thing a software decoder is missing.
#pragma once
#include <windows.h>
#include <dxva.h>
#include <stdint.h>
#include <vector>

namespace hwdec {

// Bitstream writer with emulation-prevention applied on output.
class BitWriter {
public:
    void u(uint32_t v, int n) { for (int i = n - 1; i >= 0; --i) bit((v >> i) & 1); }
    void flag(bool b) { bit(b ? 1 : 0); }
    void ue(uint32_t v) {
        uint32_t x = v + 1; int len = 0;
        for (uint32_t t = x; t > 1; t >>= 1) ++len;
        u(0, len); u(x, len + 1);
    }
    void se(int32_t v) { ue(v <= 0 ? (uint32_t)(-2 * (int64_t)v) : (uint32_t)(2 * (int64_t)v - 1)); }
    void trailing() { bit(1); while (nbits_) bit(0); }
    const std::vector<uint8_t>& rbsp() const { return buf_; }
private:
    void bit(int b) {
        cur_ = (uint8_t)((cur_ << 1) | b);
        if (++nbits_ == 8) { buf_.push_back(cur_); cur_ = 0; nbits_ = 0; }
    }
    std::vector<uint8_t> buf_;
    uint8_t cur_ = 0;
    int nbits_ = 0;
};

inline void AppendNal(std::vector<uint8_t>& out, uint8_t header, const std::vector<uint8_t>& rbsp) {
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    out.insert(out.end(), sc, sc + 4);
    out.push_back(header);
    int zeros = 0;
    for (uint8_t b : rbsp) {
        if (zeros >= 2 && b <= 3) { out.push_back(3); zeros = 0; }
        out.push_back(b);
        zeros = (b == 0) ? zeros + 1 : 0;
    }
}

inline bool IsFlat(const DXVA_Qmatrix_H264* q, bool with8x8) {
    if (!q) return true;
    for (int i = 0; i < 6; ++i) for (int j = 0; j < 16; ++j) if (q->bScalingLists4x4[i][j] != 16) return false;
    if (with8x8) for (int i = 0; i < 2; ++i) for (int j = 0; j < 64; ++j) if (q->bScalingLists8x8[i][j] != 16) return false;
    return true;
}

// DXVA scaling lists are in zig-zag (bitstream) order, which is exactly the
// order scaling_list() codes them in.
inline void WriteScalingList(BitWriter& w, const UCHAR* list, int n) {
    int last = 8;
    for (int j = 0; j < n; ++j) {
        int delta = (int)list[j] - last;
        if (delta > 127) delta -= 256;
        if (delta < -128) delta += 256;
        w.se(delta);
        last = list[j];
    }
}

// Builds "SPS + PPS" as Annex-B. Profile is always signalled as High (100):
// it is a superset of what Baseline/Main streams use, and DXVA does not tell
// us the original profile.
inline std::vector<uint8_t> BuildParamSets(const DXVA_PicParams_H264& pp, const DXVA_Qmatrix_H264* qm) {
    std::vector<uint8_t> out;
    const bool frameMbsOnly = pp.frame_mbs_only_flag != 0;
    const uint32_t mapUnits = (pp.wFrameHeightInMbsMinus1 + 1u) / (frameMbsOnly ? 1u : 2u);

    {   // ---- SPS ----
        BitWriter w;
        w.u(100, 8);            // profile_idc: High
        w.u(0, 8);              // constraint flags + reserved
        w.u(51, 8);             // level_idc 5.1 (decoder does not enforce)
        w.ue(0);                // seq_parameter_set_id
        w.ue(pp.chroma_format_idc);
        if (pp.chroma_format_idc == 3) w.flag(false);   // separate_colour_plane_flag
        w.ue(pp.bit_depth_luma_minus8);
        w.ue(pp.bit_depth_chroma_minus8);
        w.flag(false);          // qpprime_y_zero_transform_bypass_flag
        w.flag(false);          // seq_scaling_matrix_present_flag (sent in PPS instead)
        w.ue(pp.log2_max_frame_num_minus4);
        w.ue(pp.pic_order_cnt_type);
        if (pp.pic_order_cnt_type == 0) {
            w.ue(pp.log2_max_pic_order_cnt_lsb_minus4);
        } else if (pp.pic_order_cnt_type == 1) {
            // Not carried by DXVA; type 1 is very rare in practice.
            w.flag(pp.delta_pic_order_always_zero_flag != 0);
            w.se(0); w.se(0); w.ue(0);
        }
        w.ue(pp.num_ref_frames);
        w.flag(true);           // gaps_in_frame_num_value_allowed_flag (be lenient)
        w.ue(pp.wFrameWidthInMbsMinus1);
        w.ue(mapUnits - 1);
        w.flag(frameMbsOnly);
        if (!frameMbsOnly) w.flag(pp.MbaffFrameFlag != 0);
        w.flag(pp.direct_8x8_inference_flag != 0);
        w.flag(false);          // frame_cropping_flag (we copy the visible area ourselves)
        // No VUI: output order does not matter to us (pictures are taken in
        // decode order straight from the decoder's buffers, see sw_decoder.cpp).
        w.flag(false);          // vui_parameters_present_flag
        w.trailing();
        AppendNal(out, 0x67, w.rbsp());
    }

    {   // ---- PPS ----
        BitWriter w;
        w.ue(0);                // pic_parameter_set_id
        w.ue(0);                // seq_parameter_set_id
        w.flag(pp.entropy_coding_mode_flag != 0);
        w.flag(pp.pic_order_present_flag != 0);  // bottom_field_pic_order_in_frame_present_flag
        w.ue(0);                // num_slice_groups_minus1 (FMO unsupported)
        w.ue(pp.num_ref_idx_l0_active_minus1);
        w.ue(pp.num_ref_idx_l1_active_minus1);
        w.flag(pp.weighted_pred_flag != 0);
        w.u(pp.weighted_bipred_idc, 2);
        w.se(pp.pic_init_qp_minus26);
        w.se(pp.pic_init_qs_minus26);
        w.se(pp.chroma_qp_index_offset);
        w.flag(pp.deblocking_filter_control_present_flag != 0);
        w.flag(pp.constrained_intra_pred_flag != 0);
        w.flag(pp.redundant_pic_cnt_present_flag != 0);
        // High-profile extension: always present so second_chroma_qp_index_offset
        // and the 8x8 transform flag are explicit.
        const bool t8 = pp.transform_8x8_mode_flag != 0;
        w.flag(t8);
        const bool scaling = !IsFlat(qm, t8);
        w.flag(scaling);        // pic_scaling_matrix_present_flag
        if (scaling) {
            for (int i = 0; i < 6; ++i) { w.flag(true); WriteScalingList(w, qm->bScalingLists4x4[i], 16); }
            if (t8) for (int i = 0; i < 2; ++i) { w.flag(true); WriteScalingList(w, qm->bScalingLists8x8[i], 64); }
        }
        w.se(pp.second_chroma_qp_index_offset);
        w.trailing();
        AppendNal(out, 0x68, w.rbsp());
    }
    return out;
}

} // namespace hwdec
