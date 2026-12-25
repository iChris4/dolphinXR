// Copyright 2017 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/ShaderGenCommon.h"

#include <fmt/format.h>

#include "Common/FileUtil.h"
#include "Core/ConfigManager.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoConfig.h"

VRPassthroughCoverageShaderMode GetVRPassthroughCoverageShaderMode()
{
  if (!g_ActiveConfig.VRPassthroughEnabled())
    return VRPassthroughCoverageShaderMode::None;

  BlendingState blend = {};
  blend.Generate(bpmem);
  if (!blend.color_update)
    return VRPassthroughCoverageShaderMode::None;

  const bool fixed_logic_op = blend.logic_op_enable;
  // maxFragmentDualSrcAttachments limits how many color attachments the fragment shader
  // may write while dual-source blending is in use. It is 1 on desktop GPUs, so writing
  // the coverage attachment (2 attachments total) alongside SRC1 blending needs >= 2.
  // Backends without dual-source blending (Quest Adreno) never emit SRC1 factors at all
  // — ApplyDriverBugs strips them — so the limit is irrelevant and every blended draw
  // can take the single-pass MRT path instead of the costly prepass.
  const bool dual_source_exceeds_mrt_limit =
      blend.RequiresDualSrc() && g_backend_info.bSupportsDualSourceBlend &&
      g_backend_info.max_fragment_dual_src_attachments < 2;
  const bool exact_mode =
      g_ActiveConfig.vr_passthrough_coverage_mode == VRPassthroughCoverageMode::Exact;
  if (fixed_logic_op || (exact_mode && dual_source_exceeds_mrt_limit))
    return VRPassthroughCoverageShaderMode::Prepass;

  return VRPassthroughCoverageShaderMode::MRT;
}

ShaderHostConfig ShaderHostConfig::GetCurrent()
{
  ShaderHostConfig bits = {};
  bits.msaa = g_ActiveConfig.iMultisamples > 1;
  bits.ssaa =
      g_ActiveConfig.iMultisamples > 1 && g_ActiveConfig.bSSAA && g_backend_info.bSupportsSSAA;
  bits.stereo = g_ActiveConfig.stereo_mode != StereoMode::Off;
  bits.wireframe = g_ActiveConfig.bWireFrame;
  bits.per_pixel_lighting = g_ActiveConfig.bEnablePixelLighting;
  bits.vertex_rounding =
      g_ActiveConfig.UseVertexRounding() && g_ActiveConfig.stereo_mode != StereoMode::OpenXR;
  bits.fast_depth_calc = g_ActiveConfig.bFastDepthCalc;
  bits.bounding_box = g_ActiveConfig.bBBoxEnable;
  bits.backend_dual_source_blend = g_backend_info.bSupportsDualSourceBlend;
  bits.backend_geometry_shaders = g_backend_info.bSupportsGeometryShaders;
  bits.backend_early_z = g_backend_info.bSupportsEarlyZ;
  bits.backend_bbox = g_backend_info.bSupportsBBox;
  bits.backend_gs_instancing = g_backend_info.bSupportsGSInstancing;
  bits.backend_clip_control = g_backend_info.bSupportsClipControl;
  bits.backend_ssaa = g_backend_info.bSupportsSSAA;
  bits.backend_atomics = g_backend_info.bSupportsFragmentStoresAndAtomics;
  bits.backend_depth_clamp = g_backend_info.bSupportsDepthClamp;
  bits.backend_reversed_depth_range = g_backend_info.bSupportsReversedDepthRange;
  bits.backend_bitfield = g_backend_info.bSupportsBitfield;
  bits.backend_dynamic_sampler_indexing = g_backend_info.bSupportsDynamicSamplerIndexing;
  bits.backend_shader_framebuffer_fetch = g_backend_info.bSupportsFramebufferFetch;
  bits.backend_logic_op = g_backend_info.bSupportsLogicOp;
  bits.backend_palette_conversion = g_backend_info.bSupportsPaletteConversion;
  bits.enable_validation_layer = g_ActiveConfig.bEnableValidationLayer;
  bits.manual_texture_sampling = !g_ActiveConfig.bFastTextureSampling;
  bits.manual_texture_sampling_custom_texture_sizes =
      g_ActiveConfig.ManualTextureSamplingWithCustomTextureSizes();
  bits.backend_sampler_lod_bias = g_backend_info.bSupportsLodBiasInSampler;
  bits.backend_dynamic_vertex_loader = g_backend_info.bSupportsDynamicVertexLoader;
  bits.backend_vs_point_line_expand = g_ActiveConfig.UseVSForLinePointExpand();
  bits.backend_gl_layer_in_fs = g_backend_info.bSupportsGLLayerInFS;
#ifdef ENABLE_VR
  bits.vr_stereo = g_ActiveConfig.stereo_mode == StereoMode::OpenXR;
#endif
  // OpenXR stereo, the VR flat screen's own stereoscopy, or any stereoscopy on a backend without
  // geometry shaders (vr_stereo off: the VS only applies Dolphin's per-view stereo offset).
  bits.vk_multiview = g_ActiveConfig.UseStereoMultiview();
  return bits;
}

std::string GetDiskShaderCacheFileName(APIType api_type, const char* type, bool include_gameid,
                                       bool include_host_config, bool include_api)
{
  if (!File::Exists(File::GetUserPath(D_SHADERCACHE_IDX)))
    File::CreateDir(File::GetUserPath(D_SHADERCACHE_IDX));

  std::string filename = File::GetUserPath(D_SHADERCACHE_IDX);
  if (include_api)
  {
    switch (api_type)
    {
    case APIType::D3D:
      filename += "D3D";
      break;
    case APIType::Metal:
      filename += "Metal";
      break;
    case APIType::OpenGL:
      filename += "OpenGL";
      break;
    case APIType::Vulkan:
      filename += "Vulkan";
      break;
    default:
      break;
    }
    filename += '-';
  }

  filename += type;

  if (include_gameid)
  {
    filename += '-';
    filename += SConfig::GetInstance().GetGameID();
  }

  if (include_host_config)
  {
    // We're using 21 bits, so 6 hex characters.
    ShaderHostConfig host_config = ShaderHostConfig::GetCurrent();
    filename += fmt::format("-{:06X}", host_config.bits);
  }

  filename += ".cache";
  return filename;
}

void WriteIsNanHeader(ShaderCode& out, APIType api_type)
{
  if (api_type == APIType::D3D)
  {
    out.Write("bool dolphin_isnan(float f) {{\n"
              "  // Workaround for the HLSL compiler deciding that isnan can never be true and\n"
              "  // optimising away the call, even though the value can actually be NaN\n"
              "  // Just look for the bit pattern that indicates NaN instead\n"
              "  return (floatBitsToInt(f) & 0x7FFFFFFF) > 0x7F800000;\n"
              "}}\n\n");
    // If isfinite is needed, (floatBitsToInt(f) & 0x7F800000) != 0x7F800000 can be used
  }
  else
  {
    out.Write("#define dolphin_isnan(f) isnan(f)\n");
  }
}

void WriteBitfieldExtractHeader(ShaderCode& out, APIType api_type,
                                const ShaderHostConfig& host_config)
{
  // ==============================================
  //  BitfieldExtract for APIs which don't have it
  // ==============================================
  if (!host_config.backend_bitfield)
  {
    out.Write("uint bitfieldExtract(uint val, int off, int size) {{\n"
              "  // This built-in function is only supported in OpenGL 4.0+ and ES 3.1+\n"
              "  // Microsoft's HLSL compiler automatically optimises this to a bitfield extract "
              "instruction.\n"
              "  uint mask = uint((1 << size) - 1);\n"
              "  return uint(val >> off) & mask;\n"
              "}}\n\n");
    out.Write("int bitfieldExtract(int val, int off, int size) {{\n"
              "  // This built-in function is only supported in OpenGL 4.0+ and ES 3.1+\n"
              "  // Microsoft's HLSL compiler automatically optimises this to a bitfield extract "
              "instruction.\n"
              "  return ((val << (32 - size - off)) >> (32 - size));\n"
              "}}\n\n");
  }
}

static void DefineOutputMember(ShaderCode& object, APIType api_type, std::string_view qualifier,
                               std::string_view type, std::string_view name, int var_index,
                               ShaderStage stage, std::string_view semantic = {},
                               int semantic_index = -1)
{
  object.Write("\t{} {} {}", qualifier, type, name);

  if (var_index != -1)
    object.Write("{}", var_index);

  if (api_type == APIType::D3D && !semantic.empty() && stage == ShaderStage::Geometry)
  {
    if (semantic_index != -1)
      object.Write(" : {}{}", semantic, semantic_index);
    else
      object.Write(" : {}", semantic);
  }

  object.Write(";\n");
}

void GenerateVSOutputMembers(ShaderCode& object, APIType api_type, u32 texgens,
                             const ShaderHostConfig& host_config, std::string_view qualifier,
                             ShaderStage stage, bool in_interface_block)
{
  // SPIRV-Cross names all semantics as "TEXCOORD"
  // Unfortunately Geometry shaders (which also uses this function)
  // aren't supported.  The output semantic name needs to match
  // up with the input semantic name for both the next stage (pixel shader)
  // and the previous stage (vertex shader), so
  // we need to handle geometry in a special way...
  if (api_type == APIType::D3D && stage == ShaderStage::Geometry)
  {
    DefineOutputMember(object, api_type, qualifier, "float4", "pos", -1, stage, "TEXCOORD", 0);
    DefineOutputMember(object, api_type, qualifier, "float4", "colors_", 0, stage, "TEXCOORD", 1);
    DefineOutputMember(object, api_type, qualifier, "float4", "colors_", 1, stage, "TEXCOORD", 2);

    const unsigned int index_base = 3;
    unsigned int index_offset = 0;
    if (host_config.backend_geometry_shaders)
    {
      DefineOutputMember(object, api_type, qualifier, "float", "clipDist", 0, stage, "TEXCOORD",
                         index_base + index_offset);
      DefineOutputMember(object, api_type, qualifier, "float", "clipDist", 1, stage, "TEXCOORD",
                         index_base + index_offset + 1);
      index_offset += 2;
    }

    for (unsigned int i = 0; i < texgens; ++i)
    {
      DefineOutputMember(object, api_type, qualifier, "float3", "tex", i, stage, "TEXCOORD",
                         index_base + index_offset + i);
    }
    index_offset += texgens;

    if (!host_config.fast_depth_calc)
    {
      DefineOutputMember(object, api_type, qualifier, "float4", "clipPos", -1, stage, "TEXCOORD",
                         index_base + index_offset);
      index_offset++;
    }

    if (host_config.per_pixel_lighting)
    {
      DefineOutputMember(object, api_type, qualifier, "float3", "Normal", -1, stage, "TEXCOORD",
                         index_base + index_offset);
      DefineOutputMember(object, api_type, qualifier, "float3", "WorldPos", -1, stage, "TEXCOORD",
                         index_base + index_offset + 1);
      index_offset += 2;
    }

    if (host_config.vr_stereo)
    {
      // View-space position (before projection) passed to GS for per-eye HMD projection.
      DefineOutputMember(object, api_type, qualifier, "float4", "viewPos", -1, stage, "TEXCOORD",
                         index_base + index_offset);
      index_offset++;
      // Game's backend-convention NDC depth (0..1), captured in the VS before any VR position
      // replacement. Flat-interpolated (provoking vertex, bit-exact) so the PS can export the
      // console's exact depth for virtual-screen draws — perspective reprojection introduces
      // per-vertex (z*w)/w rounding noise that destroys GX's equal-depth determinism otherwise.
      // This is a native-HLSL GS struct, so the interpolation modifier is legal here.
      DefineOutputMember(object, api_type, "nointerpolation", "float", "vr_depth", -1, stage,
                         "TEXCOORD", index_base + index_offset);
      index_offset++;
    }
  }
  else
  {
    DefineOutputMember(object, api_type, qualifier, "float4", "pos", -1, stage, "SV_Position");
    DefineOutputMember(object, api_type, qualifier, "float4", "colors_", 0, stage, "COLOR", 0);
    DefineOutputMember(object, api_type, qualifier, "float4", "colors_", 1, stage, "COLOR", 1);

    if (host_config.backend_geometry_shaders && !host_config.vk_multiview)
    {
      DefineOutputMember(object, api_type, qualifier, "float", "clipDist", 0, stage,
                         "SV_ClipDistance", 0);
      DefineOutputMember(object, api_type, qualifier, "float", "clipDist", 1, stage,
                         "SV_ClipDistance", 1);
    }

    for (unsigned int i = 0; i < texgens; ++i)
      DefineOutputMember(object, api_type, qualifier, "float3", "tex", i, stage, "TEXCOORD", i);

    if (!host_config.fast_depth_calc)
      DefineOutputMember(object, api_type, qualifier, "float4", "clipPos", -1, stage, "TEXCOORD",
                         texgens);

    if (host_config.per_pixel_lighting)
    {
      DefineOutputMember(object, api_type, qualifier, "float3", "Normal", -1, stage, "TEXCOORD",
                         texgens + 1);
      DefineOutputMember(object, api_type, qualifier, "float3", "WorldPos", -1, stage, "TEXCOORD",
                         texgens + 2);
    }

    if (host_config.vr_stereo)
    {
      // View-space position (before projection) passed to GS for per-eye HMD projection.
      // Placed after clipPos (texgens+0), Normal (texgens+1), WorldPos (texgens+2).
      DefineOutputMember(object, api_type, qualifier, "float4", "viewPos", -1, stage, "TEXCOORD",
                         texgens + 3);
      // Game's backend-convention NDC depth (0..1) for exact virtual-screen depth export (see
      // the D3D geometry branch above). GLSL only allows interpolation qualifiers on interface
      // block members, not on plain struct members (VS_OUTPUT), so gate the "flat" qualifier.
      DefineOutputMember(object, api_type, in_interface_block ? "flat" : "", "float", "vr_depth",
                         -1, stage, "TEXCOORD", texgens + 4);
    }
  }
}

void AssignVSOutputMembers(ShaderCode& object, std::string_view a, std::string_view b, u32 texgens,
                           const ShaderHostConfig& host_config)
{
  object.Write("\t{}.pos = {}.pos;\n", a, b);
  object.Write("\t{}.colors_0 = {}.colors_0;\n", a, b);
  object.Write("\t{}.colors_1 = {}.colors_1;\n", a, b);

  for (unsigned int i = 0; i < texgens; ++i)
    object.Write("\t{}.tex{} = {}.tex{};\n", a, i, b, i);

  if (!host_config.fast_depth_calc)
    object.Write("\t{}.clipPos = {}.clipPos;\n", a, b);

  if (host_config.per_pixel_lighting)
  {
    object.Write("\t{}.Normal = {}.Normal;\n", a, b);
    object.Write("\t{}.WorldPos = {}.WorldPos;\n", a, b);
  }

  if (host_config.vr_stereo)
  {
    object.Write("\t{}.viewPos = {}.viewPos;\n", a, b);
    object.Write("\t{}.vr_depth = {}.vr_depth;\n", a, b);
  }

  if (host_config.backend_geometry_shaders && !host_config.vk_multiview)
  {
    object.Write("\t{}.clipDist0 = {}.clipDist0;\n", a, b);
    object.Write("\t{}.clipDist1 = {}.clipDist1;\n", a, b);
  }
}

void GenerateLineOffset(ShaderCode& object, std::string_view indent0, std::string_view indent1,
                        std::string_view pos_a, std::string_view pos_b, std::string_view sign)
{
  // GameCube/Wii's line drawing algorithm is a little quirky. It does not
  // use the correct line caps. Instead, the line caps are vertical or
  // horizontal depending the slope of the line.
  object.Write("{indent0}float2 offset;\n"
               "{indent0}float2 to = abs({pos_a}.xy / {pos_a}.w - {pos_b}.xy / {pos_b}.w);\n"
               // FIXME: What does real hardware do when line is at a 45-degree angle?
               // FIXME: Lines aren't drawn at the correct width. See Twilight Princess map.
               "{indent0}if (" I_LINEPTPARAMS ".y * to.y > " I_LINEPTPARAMS ".x * to.x) {{\n"
               // Line is more tall. Extend geometry left and right.
               // Lerp LineWidth/2 from [0..VpWidth] to [-1..1]
               "{indent1}offset = float2({sign}" I_LINEPTPARAMS ".z / " I_LINEPTPARAMS ".x, 0);\n"
               "{indent0}}} else {{\n"
               // Line is more wide. Extend geometry up and down.
               // Lerp LineWidth/2 from [0..VpHeight] to [1..-1]
               "{indent1}offset = float2(0, {sign}-" I_LINEPTPARAMS ".z / " I_LINEPTPARAMS ".y);\n"
               "{indent0}}}\n",
               fmt::arg("indent0", indent0), fmt::arg("indent1", indent1),  //
               fmt::arg("pos_a", pos_a), fmt::arg("pos_b", pos_b), fmt::arg("sign", sign));
}

void GenerateVSLineExpansion(ShaderCode& object, std::string_view indent, u32 texgens)
{
  std::string indent1 = std::string(indent) + "  ";
  object.Write("{0}other_pos = float4(dot(" I_PROJECTION "[0], other_pos), dot(" I_PROJECTION
               "[1], other_pos), dot(" I_PROJECTION "[2], other_pos), dot(" I_PROJECTION
               "[3], other_pos));\n"
               "\n"
               "{0}float expand_sign = is_right ? 1.0f : -1.0f;\n",
               indent);
  GenerateLineOffset(object, indent, indent1, "o.pos", "other_pos", "expand_sign * ");
  object.Write("\n"
               "{}o.pos.xy += offset * o.pos.w;\n",
               indent);
  if (texgens > 0)
  {
    object.Write("{}if ((" I_TEXOFFSET "[2] != 0) && is_right) {{\n", indent);
    object.Write("{}  float texOffset = 1.0 / float(" I_TEXOFFSET "[2]);\n", indent);
    for (u32 i = 0; i < texgens; i++)
    {
      object.Write("{}  if (((" I_TEXOFFSET "[0] >> {}) & 0x1) != 0)\n", indent, i);
      object.Write("{}    o.tex{}.x += texOffset;\n", indent, i);
    }
    object.Write("{}}}\n", indent);
  }
}

void GenerateVSPointExpansion(ShaderCode& object, std::string_view indent, u32 texgens)
{
  object.Write(
      "{0}float2 expand_sign = float2(is_right ? 1.0f : -1.0f, is_bottom ? -1.0f : 1.0f);\n"
      "{0}float2 offset = expand_sign * " I_LINEPTPARAMS ".ww / " I_LINEPTPARAMS ".xy;\n"
      "{0}o.pos.xy += offset * o.pos.w;\n",
      indent);
  if (texgens > 0)
  {
    object.Write("{0}if (" I_TEXOFFSET "[3] != 0) {{\n"
                 "{0}  float texOffsetMagnitude = 1.0f / float(" I_TEXOFFSET "[3]);\n"
                 "{0}  float2 texOffset = float2(is_right ? texOffsetMagnitude : 0.0f, "
                 "is_bottom ? texOffsetMagnitude : 0.0f);",
                 indent);
    for (u32 i = 0; i < texgens; i++)
    {
      object.Write("{}  if (((" I_TEXOFFSET "[1] >> {}) & 0x1) != 0)\n", indent, i);
      object.Write("{}    o.tex{}.xy += texOffset;\n", indent, i);
    }
    object.Write("{}}}\n", indent);
  }
}

void GenerateVRScreenTexGen(ShaderCode& object, std::string_view indent, std::string_view output,
                            u32 texgens)
{
  if (texgens == 0)
    return;
  // A mirrored axis (cvr_screen_texgen[1].w for x, [2].w for y): the eye's clip position of the
  // vertex mirrored in view space, as the game mirrored its reflection pass, mirrored back.
  object.Write("{0}if (" I_VR_SCREEN_TEXGEN "[0].w > 0.5)\n"
               "{0}{{\n"
               "{0}  float2 vr_screen_sign = float2(1.0 - 2.0 * " I_VR_SCREEN_TEXGEN
               "[1].w, 1.0 - 2.0 * " I_VR_SCREEN_TEXGEN "[2].w);\n"
               "{0}  float4 vr_screen_vp = float4(vp.xy * vr_screen_sign, vp.z, vp.w);\n"
               "{0}  float3 vr_screen_clip = float3(dot(row0, vr_screen_vp) * vr_screen_sign.x, "
               "dot(row1, vr_screen_vp) * vr_screen_sign.y, -dot(zrow, vr_screen_vp));\n"
               "{0}  float3 vr_screen_tc = float3(dot(" I_VR_SCREEN_TEXGEN
               "[0].xyz, vr_screen_clip), dot(" I_VR_SCREEN_TEXGEN
               "[1].xyz, vr_screen_clip), dot(" I_VR_SCREEN_TEXGEN "[2].xyz, vr_screen_clip));\n"
               "{0}  int vr_screen_texgen_index = int(" I_VR_SCREEN_TEXGEN "[0].w + 0.5) - 1;\n",
               indent);
  for (u32 i = 0; i < texgens; ++i)
  {
    object.Write("{0}  if (vr_screen_texgen_index == {1})\n"
                 "{0}    {2}.tex{1} = vr_screen_tc;\n",
                 indent, i, output);
  }
  object.Write("{}}}\n", indent);
}

void GenerateVRSceneDepthPlacement(ShaderCode& object, std::string_view indent, std::string_view vp)
{
  // The scene's clip W at the vertex's depth; a depth beyond the far plane goes far away. Any other
  // draw of the perspective route: its view point's remap, the identity unless an N64 game's
  // coordinates go back to its camera (VR::CalculateVRN64ViewRemap).
  object.Write(
      "{0}if (" I_STEREOPARAMS ".w > 1.125)\n"
      "{0}{{\n"
      "{0}  float scene_w = 1.0 / max({1}.z * " I_VR_SCREEN ".x + " I_VR_SCREEN ".y, 1.0e-7);\n"
      "{0}  {1} = float4(scene_w * ({1}.x * " I_VR_PANE_REMAP ".x + " I_VR_PANE_REMAP
      ".z), scene_w * ({1}.y * " I_VR_PANE_REMAP ".y + " I_VR_PANE_REMAP ".w), -scene_w, 1.0);\n"
      "{0}}}\n"
      "{0}else\n"
      "{0}{{\n"
      "{0}  {1}.xy = {1}.xy * " I_VR_PANE_REMAP ".xy + {1}.zz * " I_VR_PANE_REMAP ".zw;\n"
      "{0}}}\n",
      indent, vp);
}

void GenerateVRSceneScissorPlanes(ShaderCode& object, std::string_view indent, std::string_view pos,
                                  bool corrected, std::string_view clip)
{
  // The distances are linear in the vertex's view position, as is each eye's clip position: the
  // triangles are cut exactly along the planes, whatever the eye sees them from.
  object.Write("{0}if (" I_VR_PANE_CLIP ".x > -1.0e5)\n"
               "{0}{{\n",
               indent);
  if (corrected)
  {
    object.Write("{0}  float2 vr_game_xy = ({1}.xy + {1}.w * " I_VR_PIXELCENTER
                 ".xy) * sign(" I_VR_PIXELCENTER ".xy * float2(1.0, -1.0));\n",
                 indent, pos);
  }
  else
  {
    object.Write("{0}  float2 vr_game_xy = {1}.xy;\n", indent, pos);
  }
  object.Write("{0}  {1} = float4(vr_game_xy.x - " I_VR_PANE_CLIP ".x * {2}.w, " I_VR_PANE_CLIP
               ".y * {2}.w - vr_game_xy.x, vr_game_xy.y - " I_VR_PANE_CLIP
               ".z * {2}.w, " I_VR_PANE_CLIP ".w * {2}.w - vr_game_xy.y);\n"
               "{0}}}\n",
               indent, clip, pos);
}

const char* GetInterpolationQualifier(bool msaa, bool ssaa, bool in_glsl_interface_block, bool in)
{
  if (!msaa)
    return "";

  // Without GL_ARB_shading_language_420pack support, the interpolation qualifier must be
  // "centroid in" and not "centroid", even within an interface block.
  if (in_glsl_interface_block && !g_backend_info.bSupportsBindingLayout)
  {
    if (!ssaa)
      return in ? "centroid in" : "centroid out";
    else
      return in ? "sample in" : "sample out";
  }
  else
  {
    if (!ssaa)
      return "centroid";
    else
      return "sample";
  }
}
