// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
// The rounded surface, Snell refraction, and adaptive rim-lighting model is
// adapted from liquid_glass_renderer, Copyright 2025 Tim Lehmann for
// whynotmake.it, used under the MIT License.

precision highp float;

#include <impeller/types.glsl>

uniform f16sampler2D blurred_texture_sampler;
uniform f16sampler2D scene_texture_sampler;

uniform FragInfo {
  vec2 material_size;
  vec4 corner_radii;
  vec4 blurred_uv_basis;
  vec4 normal_transform;
  vec4 tint;
  float thickness;
  float refractive_index;
  float dispersion;
  float saturation;
  float tint_strength;
  float brightness;
  float light_angle;
  float light_intensity;
  float edge_strength;
  float blurred_opacity;
  float scene_opacity;
  float bevel_width_scale;
  float refraction_depth_scale;
  float rim_width;
  float rim_falloff;
  float opposite_light_strength;
  // Coordinates outside these rectangles read their edge texels, as if each
  // texture were cropped to its rectangle and sampled with clamp-to-edge.
  vec4 blurred_sample_bounds;
  vec4 scene_sample_bounds;
}
frag_info;

in highp vec2 v_blurred_texture_coords;
in highp vec2 v_scene_texture_coords;
in highp vec2 v_material_position;

out f16vec4 frag_color;

float selectedCornerRadius(vec2 centered) {
  if (centered.y < 0.0) {
    return centered.x < 0.0 ? frag_info.corner_radii.x
                            : frag_info.corner_radii.y;
  }
  return centered.x < 0.0 ? frag_info.corner_radii.w : frag_info.corner_radii.z;
}

void roundedBoxField(vec2 position,
                     float bevel,
                     out float signed_distance,
                     out float bevel_u,
                     out vec2 outward_grad) {
  vec2 half_size = max(frag_info.material_size * 0.5, vec2(0.0001));
  vec2 centered = position - half_size;
  vec2 abs_c = abs(centered);
  float radius =
      clamp(selectedCornerRadius(centered), 0.0, min(half_size.x, half_size.y));
  vec2 q = abs_c - (half_size - vec2(radius));
  vec2 outside = max(q, 0.0);
  signed_distance = length(outside) + min(max(q.x, q.y), 0.0) - radius;
  bevel_u = 0.0;
  outward_grad = vec2(0.0);

  // Below the bevel the surface is exactly flat.
  if (signed_distance <= -bevel) {
    return;
  }

  vec2 side =
      vec2(centered.x < 0.0 ? -1.0 : 1.0, centered.y < 0.0 ? -1.0 : 1.0);
  // When the bevel fits within the corner arc (bevel <= radius), every level
  // set of the exact rounded-box SDF is a smooth concentric rounded rectangle
  // with unit gradient and no medial-axis crease or corner-center singularity.
  if (bevel <= radius) {
    bevel_u = clamp((bevel + signed_distance) / bevel, 0.0, 1.0);
    if (outside.x > 0.0 && outside.y > 0.0) {
      outward_grad = normalize(outside) * side;
    } else if (outside.x > 0.0) {
      outward_grad = vec2(side.x, 0.0);
    } else if (outside.y > 0.0) {
      outward_grad = vec2(0.0, side.y);
    }
    return;
  }

  // When the bevel is wider than the corner radius (bevel > radius), the exact
  // SDF creases at 45 degrees inside the corner core (q < 0) and has a point
  // singularity at q = (0, 0). Parameterize the corner over the bevel square
  // [0, bevel]^2 from the inner flat plateau corner: rays from (0, 0) to the
  // exact outer rounded corner yield a smooth height field with exact outer
  // boundary (u == 1), exact flat interior (u == 0), and no diagonal crease.
  vec2 ab = max(abs_c - (half_size - vec2(bevel)), 0.0);
  if (ab.x <= 0.0 && ab.y <= 0.0) {
    return;
  }
  vec2 p = ab / bevel;
  if (p.y <= 0.0) {
    bevel_u = min(p.x, 1.0);
    outward_grad = vec2(side.x, 0.0);
    return;
  }
  if (p.x <= 0.0) {
    bevel_u = min(p.y, 1.0);
    outward_grad = vec2(0.0, side.y);
    return;
  }

  float rn = radius / bevel;
  float u_sq = 0.0;
  vec2 g_sq = vec2(0.0);
  if (rn < 0.25) {
    vec2 uab = min(p, vec2(1.0));
    vec2 uab2 = uab * uab;
    u_sq = sqrt(max(0.0, uab2.x + uab2.y - uab2.x * uab2.y));
    float inv_u = 1.0 / max(u_sq, 0.0001);
    g_sq = vec2(uab.x * (1.0 - uab2.y), uab.y * (1.0 - uab2.x)) * inv_u;
  }
  if (radius <= 0.001) {
    bevel_u = u_sq;
    outward_grad = g_sq * side;
    return;
  }

  float cn = 1.0 - rn;
  float u_rad;
  vec2 g_rad;
  if (p.y <= p.x * cn) {
    u_rad = min(p.x, 1.0);
    g_rad = vec2(1.0, 0.0);
  } else if (p.x <= p.y * cn) {
    u_rad = min(p.y, 1.0);
    g_rad = vec2(0.0, 1.0);
  } else {
    float r2 = dot(p, p);
    float diff = p.x - p.y;
    float rn2 = rn * rn;
    float cn2 = cn * cn;
    float s = sqrt(max(rn2 * r2 - cn2 * diff * diff, 1e-8));
    float denom = cn * (p.x + p.y) + s;
    float inv_denom = 1.0 / max(denom, 1e-6);
    float raw_u = r2 * inv_denom;
    float inv_s = 1.0 / s;
    vec2 d_denom = vec2(cn + (rn2 * p.x - cn2 * diff) * inv_s,
                        cn + (rn2 * p.y + cn2 * diff) * inv_s);
    u_rad = min(raw_u, 1.0);
    g_rad = (2.0 * p - raw_u * d_denom) * inv_denom;
  }
  if (rn < 0.25) {
    float blend = smoothstep(0.0, 0.25, rn);
    bevel_u = mix(u_sq, u_rad, blend);
    outward_grad = mix(g_sq, g_rad, blend) * side;
  } else {
    bevel_u = u_rad;
    outward_grad = g_rad * side;
  }
}

vec2 blurredUvOffset(vec2 pixel_offset) {
  return frag_info.blurred_uv_basis.xy * pixel_offset.x +
         frag_info.blurred_uv_basis.zw * pixel_offset.y;
}

vec4 sampleFrost(vec2 pixel_offset, float spread) {
  vec2 coords = clamp(
      v_blurred_texture_coords + blurredUvOffset(pixel_offset * spread),
      frag_info.blurred_sample_bounds.xy, frag_info.blurred_sample_bounds.zw);
  return vec4(texture(blurred_texture_sampler, coords)) *
         frag_info.blurred_opacity;
}

vec3 straightRgb(vec4 color) {
  return color.rgb / max(color.a, 0.00001);
}

vec3 adaptiveHighlightColor(vec3 background_color) {
  const vec3 luma_weights = vec3(0.299, 0.587, 0.114);
  float luminance = dot(background_color, luma_weights);
  float maximum =
      max(max(background_color.r, background_color.g), background_color.b);
  float minimum =
      min(min(background_color.r, background_color.g), background_color.b);
  float color_saturation = maximum > 0.0 ? (maximum - minimum) / maximum : 0.0;
  vec3 colored_highlight = vec3(1.0);
  if (luminance > 0.001) {
    colored_highlight = background_color / luminance;
    float gray = dot(colored_highlight, luma_weights);
    colored_highlight = min(mix(vec3(gray), colored_highlight, 1.3), vec3(1.0));
  }
  float color_influence =
      smoothstep(0.0, 0.6, luminance) * smoothstep(0.0, 0.4, color_saturation);
  return mix(vec3(1.0), colored_highlight, color_influence);
}

vec3 glassLighting(vec2 outward_dir,
                   float signed_distance,
                   float thickness,
                   float u,
                   vec2 light_direction,
                   vec3 background_color) {
  float surface_shape = u * u;
  float thickness_factor = clamp((thickness - 5.0) * 0.5, 0.0, 1.0);
  float rim_position =
      min(signed_distance, 0.0) / max(frag_info.rim_width, 0.0001);
  float rim = 1.0 / (1.0 + frag_info.rim_falloff * rim_position * rim_position);
  if (surface_shape < 0.01 || thickness_factor < 0.01 || rim < 0.01 ||
      frag_info.light_intensity < 0.01 || frag_info.edge_strength < 0.01) {
    return vec3(0.0);
  }

  float main_light = max(0.0, dot(outward_dir, light_direction));
  float opposite_light = max(0.0, dot(outward_dir, -light_direction));
  float influence =
      main_light + opposite_light * frag_info.opposite_light_strength;
  float directional = mix(0.12, 1.0, influence * influence);
  vec3 highlight_color = adaptiveHighlightColor(background_color);
  return highlight_color *
         (0.42 * directional * frag_info.light_intensity * rim *
          thickness_factor * surface_shape * frag_info.edge_strength);
}

vec3 applyGlassTint(vec3 color) {
  float strength = clamp(frag_info.tint_strength * frag_info.tint.a, 0.0, 1.0);
  float tint_luminance = dot(frag_info.tint.rgb, vec3(0.299, 0.587, 0.114));
  if (tint_luminance < 0.5) {
    return mix(color, color * frag_info.tint.rgb * 2.0, strength);
  }
  vec3 screened =
      vec3(1.0) - (vec3(1.0) - color) * (vec3(1.0) - frag_info.tint.rgb);
  return mix(color, screened, strength);
}

vec4 applyMaterialCoverage(vec4 material, float coverage) {
  if (coverage >= 1.0) {
    return material;
  }
  vec2 scene_coords =
      clamp(v_scene_texture_coords, frag_info.scene_sample_bounds.xy,
            frag_info.scene_sample_bounds.zw);
  vec4 scene = vec4(texture(scene_texture_sampler, scene_coords)) *
               frag_info.scene_opacity;
  // A backdrop filter replaces scene pixels. Shape coverage must interpolate
  // that replacement with the original premultiplied scene, including alpha.
  // Ordinary image filtering supplies zero scene opacity and remains masked.
  return mix(scene, material, coverage);
}

void main() {
  float thickness = max(frag_info.thickness, 0.0001);
  float bevel_width = max(thickness * frag_info.bevel_width_scale, 0.0001);
  float signed_distance;
  float bevel_u;
  vec2 outward_grad;
  roundedBoxField(v_material_position, bevel_width, signed_distance, bevel_u,
                  outward_grad);

  float foreground_alpha = clamp(0.5 - signed_distance, 0.0, 1.0);
  if (foreground_alpha < 0.004) {
    frag_color = f16vec4(applyMaterialCoverage(vec4(0.0), 0.0));
    return;
  }

  vec2 outward_dir = vec2(0.0);
  vec2 displacement = vec2(0.0);
  if (signed_distance > -bevel_width && bevel_u > 0.0) {
    float grad_len = length(outward_grad);
    if (grad_len > 0.0001) {
      outward_dir = normalize(frag_info.normal_transform.xy * outward_grad.x +
                              frag_info.normal_transform.zw * outward_grad.y);
    }
    const float kMaxSlope = 0.85;
    float slope = clamp(kMaxSlope * bevel_u * bevel_u * min(grad_len, 1.0), 0.0,
                        kMaxSlope);
    float normal_z = sqrt(max(0.0, 1.0 - slope * slope));
    vec3 surface_normal = normalize(
        vec3(outward_dir * (slope / frag_info.bevel_width_scale), normal_z));
    float height = thickness * normal_z;
    vec3 incident = vec3(0.0, 0.0, -1.0);
    vec3 refracted_ray = refract(incident, surface_normal,
                                 1.0 / max(frag_info.refractive_index, 1.0));
    float ray_length =
        (height + thickness * 8.0) / max(0.001, abs(refracted_ray.z));
    displacement =
        refracted_ray.xy * ray_length * frag_info.refraction_depth_scale;
  }

  vec4 refracted_green = sampleFrost(displacement, 1.0);
  vec3 refracted_rgb = straightRgb(refracted_green);
  if (frag_info.dispersion > 0.0001 && any(notEqual(displacement, vec2(0.0)))) {
    float chroma = frag_info.dispersion * 0.5;
    vec4 refracted_red = sampleFrost(displacement, 1.0 + chroma);
    vec4 refracted_blue = sampleFrost(displacement, 1.0 - chroma);
    refracted_rgb = vec3(straightRgb(refracted_red).r, refracted_rgb.g,
                         straightRgb(refracted_blue).b);
  }

  float material_alpha = refracted_green.a;
  vec3 material_rgb = applyGlassTint(refracted_rgb);
  vec2 light_direction =
      vec2(cos(frag_info.light_angle), sin(frag_info.light_angle));
  material_rgb += glassLighting(outward_dir, signed_distance, thickness,
                                bevel_u, light_direction, refracted_rgb);
  float luminance = dot(material_rgb, vec3(0.2126, 0.7152, 0.0722));
  material_rgb = mix(vec3(luminance), material_rgb, frag_info.saturation);
  material_rgb += frag_info.brightness >= 0.0
                      ? frag_info.brightness * (1.0 - material_rgb)
                      : frag_info.brightness * material_rgb;
  material_rgb = clamp(material_rgb, 0.0, 1.0);

  frag_color = f16vec4(applyMaterialCoverage(
      vec4(material_rgb * material_alpha, material_alpha), foreground_alpha));
}
