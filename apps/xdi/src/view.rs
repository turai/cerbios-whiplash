//! Draws the picture into the window, as large as it fits.

use crate::protocol::Picture;
use std::sync::Arc;
use winit::window::Window;

const SHADER: &str = "
struct Out { @builtin(position) at: vec4f, @location(0) uv: vec2f }
@group(0) @binding(0) var<uniform> size: vec4f;
@group(0) @binding(1) var picture: texture_2d<f32>;
@group(0) @binding(2) var smooth_: sampler;
@vertex fn corner(@builtin(vertex_index) i: u32) -> Out {
    let uv = vec2f(f32(i & 1u), f32(i >> 1u));
    return Out(vec4f((uv * 2.0 - 1.0) * vec2f(size.x, -size.y), 0.0, 1.0), uv);
}
@fragment fn pixel(in: Out) -> @location(0) vec4f { return textureSample(picture, smooth_, in.uv); }
";

pub struct View {
    surface: wgpu::Surface<'static>,
    device: wgpu::Device,
    queue: wgpu::Queue,
    config: wgpu::SurfaceConfiguration,
    pipeline: wgpu::RenderPipeline,
    size: wgpu::Buffer,
    sampler: wgpu::Sampler,
    picture: Option<(wgpu::Texture, wgpu::BindGroup)>,
}

impl View {
    pub fn new(window: Arc<Window>) -> Result<View, String> {
        pollster::block_on(Self::open(window))
    }

    async fn open(window: Arc<Window>) -> Result<View, String> {
        let pixels = window.inner_size();
        let instance = wgpu::Instance::new(wgpu::InstanceDescriptor::new_without_display_handle_from_env());
        let surface = instance.create_surface(window).map_err(|e| e.to_string())?;
        let adapter = instance
            .request_adapter(&wgpu::RequestAdapterOptions { compatible_surface: Some(&surface), ..Default::default() })
            .await
            .map_err(|e| e.to_string())?;
        let limits = wgpu::Limits::downlevel_defaults().using_resolution(adapter.limits());
        let (device, queue) =
            adapter.request_device(&wgpu::DeviceDescriptor { required_limits: limits, ..Default::default() }).await.map_err(|e| e.to_string())?;
        let mut config = surface.get_default_config(&adapter, pixels.width.max(1), pixels.height.max(1)).ok_or("this GPU cannot draw into the window")?;
        // The console's colours go to the screen as they are.
        if let Some(plain) = surface.get_capabilities(&adapter).formats.iter().find(|f| !f.has_srgb_suffix()) {
            config.format = *plain;
        }
        surface.configure(&device, &config);

        let shader = device.create_shader_module(wgpu::ShaderModuleDescriptor { label: None, source: wgpu::ShaderSource::Wgsl(SHADER.into()) });
        let pipeline = device.create_render_pipeline(&wgpu::RenderPipelineDescriptor {
            label: None,
            layout: None,
            vertex: wgpu::VertexState { module: &shader, entry_point: None, compilation_options: Default::default(), buffers: &[] },
            primitive: wgpu::PrimitiveState { topology: wgpu::PrimitiveTopology::TriangleStrip, ..Default::default() },
            depth_stencil: None,
            multisample: Default::default(),
            fragment: Some(wgpu::FragmentState {
                module: &shader,
                entry_point: None,
                compilation_options: Default::default(),
                targets: &[Some(config.format.into())],
            }),
            multiview_mask: None,
            cache: None,
        });
        let size = device.create_buffer(&wgpu::BufferDescriptor {
            label: None,
            size: 16,
            usage: wgpu::BufferUsages::UNIFORM | wgpu::BufferUsages::COPY_DST,
            mapped_at_creation: false,
        });
        let sampler = device.create_sampler(&wgpu::SamplerDescriptor {
            mag_filter: wgpu::FilterMode::Linear,
            min_filter: wgpu::FilterMode::Linear,
            ..Default::default()
        });
        Ok(View { surface, device, queue, config, pipeline, size, sampler, picture: None })
    }

    pub fn resize(&mut self, width: u32, height: u32) {
        if width > 0 && height > 0 {
            (self.config.width, self.config.height) = (width, height);
            self.surface.configure(&self.device, &self.config);
        }
    }

    /// Sends a new picture to the GPU.
    pub fn update(&mut self, picture: &Picture) {
        if picture.width == 0 {
            return;
        }
        let extent = wgpu::Extent3d { width: picture.width, height: picture.height, depth_or_array_layers: 1 };
        if self.picture.as_ref().is_none_or(|(t, _)| t.size() != extent) {
            let texture = self.device.create_texture(&wgpu::TextureDescriptor {
                label: None,
                size: extent,
                mip_level_count: 1,
                sample_count: 1,
                dimension: wgpu::TextureDimension::D2,
                format: wgpu::TextureFormat::Rgba8Unorm,
                usage: wgpu::TextureUsages::TEXTURE_BINDING | wgpu::TextureUsages::COPY_DST,
                view_formats: &[],
                texture_binding_view_dimension: None,
            });
            let group = self.device.create_bind_group(&wgpu::BindGroupDescriptor {
                label: None,
                layout: &self.pipeline.get_bind_group_layout(0),
                entries: &[
                    wgpu::BindGroupEntry { binding: 0, resource: self.size.as_entire_binding() },
                    wgpu::BindGroupEntry { binding: 1, resource: wgpu::BindingResource::TextureView(&texture.create_view(&Default::default())) },
                    wgpu::BindGroupEntry { binding: 2, resource: wgpu::BindingResource::Sampler(&self.sampler) },
                ],
            });
            self.picture = Some((texture, group));
        }
        let (texture, _) = self.picture.as_ref().unwrap();
        self.queue.write_texture(
            texture.as_image_copy(),
            &picture.rgba,
            wgpu::TexelCopyBufferLayout { offset: 0, bytes_per_row: Some(picture.width * 4), rows_per_image: None },
            extent,
        );
    }

    /// `aspect`: the picture's shape on a TV, width by height.
    pub fn draw(&mut self, aspect: f32) {
        use wgpu::CurrentSurfaceTexture::*;
        let target = match self.surface.get_current_texture() {
            Success(t) | Suboptimal(t) => t,
            Outdated | Lost => {
                self.surface.configure(&self.device, &self.config);
                match self.surface.get_current_texture() {
                    Success(t) | Suboptimal(t) => t,
                    _ => return,
                }
            }
            _ => return,
        };
        let window = self.config.width as f32 / self.config.height as f32;
        let size = [(aspect / window).min(1.0), (window / aspect).min(1.0), 0.0, 0.0];
        self.queue.write_buffer(&self.size, 0, &size.map(f32::to_le_bytes).concat());
        let view = target.texture.create_view(&Default::default());
        let mut commands = self.device.create_command_encoder(&Default::default());
        {
            let mut pass = commands.begin_render_pass(&wgpu::RenderPassDescriptor {
                color_attachments: &[Some(wgpu::RenderPassColorAttachment {
                    view: &view,
                    depth_slice: None,
                    resolve_target: None,
                    ops: wgpu::Operations { load: wgpu::LoadOp::Clear(wgpu::Color::BLACK), store: wgpu::StoreOp::Store },
                })],
                ..Default::default()
            });
            if let Some((_, group)) = &self.picture {
                pass.set_pipeline(&self.pipeline);
                pass.set_bind_group(0, group, &[]);
                pass.draw(0..4, 0..1);
            }
        }
        self.queue.submit([commands.finish()]);
        self.queue.present(target);
    }
}
