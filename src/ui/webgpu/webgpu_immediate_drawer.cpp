/**
 * @file        ui/webgpu/webgpu_immediate_drawer.cpp
 * @brief       ImGui / immediate-mode drawing for the WebGPU presenter
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ui/webgpu/webgpu_immediate_drawer.h>

#include <algorithm>
#include <cstring>

#include <rex/logging.h>

namespace rex::ui::webgpu {

namespace {

constexpr char kUIShader[] = R"(
struct VsOut {
  @builtin(position) position : vec4f,
  @location(0) uv : vec2f,
  @location(1) color : vec4f,
};
// xy: 2 / coordinate space size.
@group(0) @binding(0) var<uniform> scale : vec4f;
@group(1) @binding(0) var tex : texture_2d<f32>;
@group(1) @binding(1) var samp : sampler;

@vertex fn vs(@location(0) p : vec2f, @location(1) uv : vec2f,
              @location(2) color : vec4f) -> VsOut {
  var o : VsOut;
  o.position = vec4f(p.x * scale.x - 1.0, 1.0 - p.y * scale.y, 0.0, 1.0);
  o.uv = uv;
  o.color = color;
  return o;
}

@fragment fn fs(i : VsOut) -> @location(0) vec4f {
  return i.color * textureSample(tex, samp, i.uv);
}
)";

}  // namespace

UITextureResource::~UITextureResource() {
  if (!context) return;
  context->Release(bind_group, wgpuBindGroupRelease);
  context->Release(view, wgpuTextureViewRelease);
  context->Release(texture, wgpuTextureRelease);
}

// --- Recording (UI thread) ----------------------------------------------------

std::unique_ptr<ImmediateTexture> WebGpuImmediateDrawer::CreateTexture(
    uint32_t width, uint32_t height, ImmediateTextureFilter filter, bool is_repeated,
    const uint8_t* data) {
  auto resource = std::make_shared<UITextureResource>();
  resource->context = context_;
  resource->width = std::max(width, 1u);
  resource->height = std::max(height, 1u);
  resource->linear = filter == ImmediateTextureFilter::kLinear;
  resource->repeat = is_repeated;
  resource->pixels.resize(size_t(resource->width) * resource->height * 4, 0xFF);
  if (data && width && height) {
    std::memcpy(resource->pixels.data(), data, size_t(width) * height * 4);
  }
  return std::make_unique<WebGpuImmediateTexture>(width, height, std::move(resource));
}

void WebGpuImmediateDrawer::Begin(UIDrawContext& ui_draw_context, float coordinate_space_width,
                                  float coordinate_space_height) {
  ImmediateDrawer::Begin(ui_draw_context, coordinate_space_width, coordinate_space_height);
  // Only the presenter's own contexts carry a list.
  list_ = &static_cast<WebGpuUIDrawContext&>(ui_draw_context).list();
  list_->render_target_width = ui_draw_context.render_target_width();
  list_->render_target_height = ui_draw_context.render_target_height();
  list_->coordinate_space_width = this->coordinate_space_width();
  list_->coordinate_space_height = this->coordinate_space_height();
}

void WebGpuImmediateDrawer::BeginDrawBatch(const ImmediateDrawBatch& batch) {
  batch_first_vertex_ = uint32_t(list_->vertices.size());
  batch_first_index_ = uint32_t(list_->indices.size());
  batch_indexed_ = batch.indices != nullptr;
  if (batch.vertices && batch.vertex_count > 0) {
    list_->vertices.insert(list_->vertices.end(), batch.vertices,
                           batch.vertices + batch.vertex_count);
  }
  if (batch.indices && batch.index_count > 0) {
    list_->indices.insert(list_->indices.end(), batch.indices, batch.indices + batch.index_count);
  }
}

void WebGpuImmediateDrawer::Draw(const ImmediateDraw& draw) {
  if (draw.count <= 0) return;
  UIDrawList::Command command;
  if (!ScissorToRenderTarget(draw, command.scissor[0], command.scissor[1], command.scissor[2],
                             command.scissor[3])) {
    return;
  }
  command.primitive_type = draw.primitive_type;
  command.indexed = batch_indexed_;
  command.count = uint32_t(draw.count);
  if (batch_indexed_) {
    command.first = batch_first_index_ + uint32_t(draw.index_offset);
    command.base_vertex = int32_t(batch_first_vertex_) + draw.base_vertex;
  } else {
    command.first = batch_first_vertex_ + uint32_t(draw.base_vertex);
    command.base_vertex = 0;
  }
  if (draw.texture) {
    command.texture = static_cast<WebGpuImmediateTexture*>(draw.texture)->resource;
  }
  list_->commands.push_back(std::move(command));
}

void WebGpuImmediateDrawer::EndDrawBatch() {}

void WebGpuImmediateDrawer::End() {
  list_ = nullptr;
  ImmediateDrawer::End();
}

// --- Replay (device thread) ---------------------------------------------------

WebGpuUIRenderer::~WebGpuUIRenderer() {
  for (WGPURenderPipeline pipeline : pipelines_) {
    if (pipeline) wgpuRenderPipelineRelease(pipeline);
  }
  for (WGPUSampler sampler : samplers_) {
    if (sampler) wgpuSamplerRelease(sampler);
  }
  if (constants_group_) wgpuBindGroupRelease(constants_group_);
  if (constants_) wgpuBufferRelease(constants_);
  if (texture_layout_) wgpuBindGroupLayoutRelease(texture_layout_);
  if (constants_layout_) wgpuBindGroupLayoutRelease(constants_layout_);
  if (vertex_buffer_) wgpuBufferRelease(vertex_buffer_);
  if (index_buffer_) wgpuBufferRelease(index_buffer_);
}

bool WebGpuUIRenderer::Initialize(std::shared_ptr<WebGpuContext> context,
                                  WGPUTextureFormat format) {
  context_ = std::move(context);
  WGPUDevice device = context_->device();

  WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
  wgsl.code = Str(kUIShader);
  WGPUShaderModuleDescriptor module_desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  module_desc.nextInChain = &wgsl.chain;
  module_desc.label = Str("rex ui");
  WGPUShaderModule module = wgpuDeviceCreateShaderModule(device, &module_desc);

  WGPUBindGroupLayoutEntry constants_entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
  constants_entry.binding = 0;
  constants_entry.visibility = WGPUShaderStage_Vertex;
  constants_entry.buffer.type = WGPUBufferBindingType_Uniform;
  WGPUBindGroupLayoutDescriptor constants_layout_desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  constants_layout_desc.entryCount = 1;
  constants_layout_desc.entries = &constants_entry;
  constants_layout_ = wgpuDeviceCreateBindGroupLayout(device, &constants_layout_desc);

  WGPUBindGroupLayoutEntry texture_entries[2] = {WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT,
                                                 WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT};
  texture_entries[0].binding = 0;
  texture_entries[0].visibility = WGPUShaderStage_Fragment;
  texture_entries[0].texture.sampleType = WGPUTextureSampleType_Float;
  texture_entries[0].texture.viewDimension = WGPUTextureViewDimension_2D;
  texture_entries[1].binding = 1;
  texture_entries[1].visibility = WGPUShaderStage_Fragment;
  texture_entries[1].sampler.type = WGPUSamplerBindingType_Filtering;
  WGPUBindGroupLayoutDescriptor texture_layout_desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  texture_layout_desc.entryCount = 2;
  texture_layout_desc.entries = texture_entries;
  texture_layout_ = wgpuDeviceCreateBindGroupLayout(device, &texture_layout_desc);

  WGPUBindGroupLayout layouts[2] = {constants_layout_, texture_layout_};
  WGPUPipelineLayoutDescriptor pipeline_layout_desc = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  pipeline_layout_desc.bindGroupLayoutCount = 2;
  pipeline_layout_desc.bindGroupLayouts = layouts;
  WGPUPipelineLayout pipeline_layout = wgpuDeviceCreatePipelineLayout(device, &pipeline_layout_desc);

  WGPUVertexAttribute attributes[3] = {};
  attributes[0] = {nullptr, WGPUVertexFormat_Float32x2, offsetof(ImmediateVertex, x), 0};
  attributes[1] = {nullptr, WGPUVertexFormat_Float32x2, offsetof(ImmediateVertex, u), 1};
  attributes[2] = {nullptr, WGPUVertexFormat_Unorm8x4, offsetof(ImmediateVertex, color), 2};
  WGPUVertexBufferLayout vertex_layout = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
  vertex_layout.stepMode = WGPUVertexStepMode_Vertex;
  vertex_layout.arrayStride = sizeof(ImmediateVertex);
  vertex_layout.attributeCount = 3;
  vertex_layout.attributes = attributes;

  WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
  blend.color = {WGPUBlendOperation_Add, WGPUBlendFactor_SrcAlpha,
                 WGPUBlendFactor_OneMinusSrcAlpha};
  blend.alpha = {WGPUBlendOperation_Add, WGPUBlendFactor_One, WGPUBlendFactor_One};
  WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
  target.format = format;
  target.blend = &blend;
  target.writeMask = WGPUColorWriteMask_All;
  WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
  fragment.module = module;
  fragment.entryPoint = Str("fs");
  fragment.targetCount = 1;
  fragment.targets = &target;

  for (int i = 0; i < 2; ++i) {
    WGPURenderPipelineDescriptor desc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    desc.label = Str(i ? "rex ui triangles" : "rex ui lines");
    desc.layout = pipeline_layout;
    desc.vertex.module = module;
    desc.vertex.entryPoint = Str("vs");
    desc.vertex.bufferCount = 1;
    desc.vertex.buffers = &vertex_layout;
    desc.primitive.topology = i ? WGPUPrimitiveTopology_TriangleList : WGPUPrimitiveTopology_LineList;
    desc.primitive.cullMode = WGPUCullMode_None;
    desc.fragment = &fragment;
    pipelines_[i] = wgpuDeviceCreateRenderPipeline(device, &desc);
  }
  wgpuPipelineLayoutRelease(pipeline_layout);
  wgpuShaderModuleRelease(module);

  for (int i = 0; i < 4; ++i) {
    const bool linear = i & 1, repeat = i & 2;
    WGPUSamplerDescriptor desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
    desc.minFilter = desc.magFilter = linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
    desc.addressModeU = desc.addressModeV =
        repeat ? WGPUAddressMode_Repeat : WGPUAddressMode_ClampToEdge;
    samplers_[i] = wgpuDeviceCreateSampler(device, &desc);
  }

  WGPUBufferDescriptor constants_desc = WGPU_BUFFER_DESCRIPTOR_INIT;
  constants_desc.size = 16;
  constants_desc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
  constants_ = wgpuDeviceCreateBuffer(device, &constants_desc);
  WGPUBindGroupEntry constants_group_entry = WGPU_BIND_GROUP_ENTRY_INIT;
  constants_group_entry.binding = 0;
  constants_group_entry.buffer = constants_;
  constants_group_entry.size = 16;
  WGPUBindGroupDescriptor constants_group_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  constants_group_desc.layout = constants_layout_;
  constants_group_desc.entryCount = 1;
  constants_group_desc.entries = &constants_group_entry;
  constants_group_ = wgpuDeviceCreateBindGroup(device, &constants_group_desc);

  white_ = std::make_shared<UITextureResource>();
  white_->context = context_;
  white_->width = white_->height = 1;
  white_->pixels.assign(4, 0xFF);
  return pipelines_[0] && pipelines_[1] && EnsureTexture(*white_);
}

bool WebGpuUIRenderer::EnsureTexture(UITextureResource& resource) {
  if (resource.bind_group) return true;
  WGPUDevice device = context_->device();
  WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
  desc.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
  desc.dimension = WGPUTextureDimension_2D;
  desc.size = {resource.width, resource.height, 1};
  desc.format = WGPUTextureFormat_RGBA8Unorm;
  resource.texture = wgpuDeviceCreateTexture(device, &desc);
  if (!resource.texture) return false;
  WGPUTexelCopyTextureInfo destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  destination.texture = resource.texture;
  WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  layout.bytesPerRow = resource.width * 4;
  layout.rowsPerImage = resource.height;
  wgpuQueueWriteTexture(context_->queue(), &destination, resource.pixels.data(),
                        resource.pixels.size(), &layout, &desc.size);
  resource.pixels.clear();
  resource.pixels.shrink_to_fit();
  resource.view = wgpuTextureCreateView(resource.texture, nullptr);
  WGPUBindGroupEntry entries[2] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT};
  entries[0].binding = 0;
  entries[0].textureView = resource.view;
  entries[1].binding = 1;
  entries[1].sampler = samplers_[(resource.linear ? 1 : 0) | (resource.repeat ? 2 : 0)];
  WGPUBindGroupDescriptor group_desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  group_desc.layout = texture_layout_;
  group_desc.entryCount = 2;
  group_desc.entries = entries;
  resource.bind_group = wgpuDeviceCreateBindGroup(device, &group_desc);
  return resource.bind_group != nullptr;
}

WGPUBuffer WebGpuUIRenderer::EnsureBuffer(WGPUBuffer& buffer, uint64_t& capacity, uint64_t size,
                                          WGPUBufferUsage usage) {
  if (buffer && capacity >= size) return buffer;
  if (buffer) wgpuBufferRelease(buffer);
  capacity = std::max<uint64_t>(size, std::max<uint64_t>(capacity * 2, 64 * 1024));
  WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
  desc.size = capacity;
  desc.usage = usage | WGPUBufferUsage_CopyDst;
  buffer = wgpuDeviceCreateBuffer(context_->device(), &desc);
  return buffer;
}

void WebGpuUIRenderer::Prepare(UIDrawList& list) {
  if (list.commands.empty()) return;
  const float scale[4] = {2.0f / list.coordinate_space_width, 2.0f / list.coordinate_space_height,
                          0.0f, 0.0f};
  wgpuQueueWriteBuffer(context_->queue(), constants_, 0, scale, sizeof(scale));
  const uint64_t vertex_bytes = list.vertices.size() * sizeof(ImmediateVertex);
  if (vertex_bytes) {
    EnsureBuffer(vertex_buffer_, vertex_capacity_, vertex_bytes, WGPUBufferUsage_Vertex);
    wgpuQueueWriteBuffer(context_->queue(), vertex_buffer_, 0, list.vertices.data(),
                         vertex_bytes);
  }
  if (!list.indices.empty()) {
    if (list.indices.size() & 1) list.indices.push_back(0);  // writes are 4-byte multiples
    const uint64_t index_bytes = list.indices.size() * sizeof(uint16_t);
    EnsureBuffer(index_buffer_, index_capacity_, index_bytes, WGPUBufferUsage_Index);
    wgpuQueueWriteBuffer(context_->queue(), index_buffer_, 0, list.indices.data(), index_bytes);
  }
  for (UIDrawList::Command& command : list.commands) {
    if (command.texture && !EnsureTexture(*command.texture)) {
      command.texture.reset();
    }
  }
}

void WebGpuUIRenderer::Draw(WGPURenderPassEncoder pass, const UIDrawList& list,
                            uint32_t target_width, uint32_t target_height) {
  if (list.commands.empty() || list.vertices.empty()) return;
  wgpuRenderPassEncoderSetBindGroup(pass, 0, constants_group_, 0, nullptr);
  wgpuRenderPassEncoderSetVertexBuffer(pass, 0, vertex_buffer_, 0,
                                       list.vertices.size() * sizeof(ImmediateVertex));
  if (!list.indices.empty()) {
    wgpuRenderPassEncoderSetIndexBuffer(pass, index_buffer_, WGPUIndexFormat_Uint16, 0,
                                        list.indices.size() * sizeof(uint16_t));
  }
  int bound_pipeline = -1;
  const UITextureResource* bound_texture = nullptr;
  for (const UIDrawList::Command& command : list.commands) {
    const int pipeline = command.primitive_type == ImmediatePrimitiveType::kLines ? 0 : 1;
    if (pipeline != bound_pipeline) {
      wgpuRenderPassEncoderSetPipeline(pass, pipelines_[pipeline]);
      bound_pipeline = pipeline;
    }
    const UITextureResource* texture = command.texture ? command.texture.get() : white_.get();
    if (texture != bound_texture) {
      wgpuRenderPassEncoderSetBindGroup(pass, 1, texture->bind_group, 0, nullptr);
      bound_texture = texture;
    }
    // The list was recorded for the surface size at the time; clamp in case
    // the surface shrank since.
    const uint32_t x = std::min(command.scissor[0], target_width);
    const uint32_t y = std::min(command.scissor[1], target_height);
    const uint32_t width = std::min(command.scissor[2], target_width - x);
    const uint32_t height = std::min(command.scissor[3], target_height - y);
    if (!width || !height) continue;
    wgpuRenderPassEncoderSetScissorRect(pass, x, y, width, height);
    if (command.indexed) {
      wgpuRenderPassEncoderDrawIndexed(pass, command.count, 1, command.first, command.base_vertex,
                                       0);
    } else {
      wgpuRenderPassEncoderDraw(pass, command.count, 1, command.first, 0);
    }
  }
}

}  // namespace rex::ui::webgpu
