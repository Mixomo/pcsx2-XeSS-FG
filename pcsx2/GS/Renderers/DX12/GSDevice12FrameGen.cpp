// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// fg-exp: frame generation for the D3D12 renderer.
//
//  1. SetFrameGenInputs() rasterizes the motion vectors reconstructed by GSMotionVectors into a
//     window-sized RGBA16F target (+ a D32 depth buffer copied to R32F).
//  2. When built with the Intel XeSS SDK (ENABLE_XEFG) and GSConfig.FrameGeneration is set, the
//     swap chain is wrapped by the XeFG proxy swap chain and those buffers are tagged every frame,
//     so XeFG inserts one interpolated frame between every two presented frames.
//
// Needs proper testing: pacing against PCSX2's own frame limiter, window resizes and fullscreen
// switches, and behaviour when the game shows the same frame twice (30 FPS games).

#include "GS/Renderers/DX12/GSDevice12.h"
#include "GS/Renderers/DX12/D3D12Builders.h"
#include "GS/Renderers/DX12/GSTexture12.h"
#include "GS/GSMotionVectors.h"
#include "GS/GS.h"
#include "GS/GSGL.h"
#include "Host.h"
#include "PerformanceMetrics.h"
#include "MTGS.h"
#include "VMManager.h"

#include "common/Console.h"
#include "common/Error.h"
#include "common/StringUtil.h"
#include "common/Timer.h"

#include <atomic>
#include <cstring>
#include <chrono>
#include <thread>
#include <clocale>
#include <locale>

#ifdef ENABLE_XEFG
#include "xell/xell_d3d12.h"
#include "xess_fg/xefg_swapchain.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#include "xess_fg/xefg_swapchain_debug.h"
#include "GS/Renderers/DX12/XeFGPacing.h"
#endif

// ------------------------------------------------------------------------------------------------
// Inputs: motion vector pass, depth copy, debug view
// ------------------------------------------------------------------------------------------------

bool GSDevice12::CompileFrameGenPipelines()
{
	const std::optional<std::string> source = ReadShaderSource("shaders/dx11/motionvectors.fx");
	if (!source)
	{
		Console.Warning("D3D12: Failed to read shaders/dx11/motionvectors.fx, frame generation inputs disabled.");
		return false;
	}

	ShaderMacro vs_macros;
	vs_macros.AddMacro("VERTEX_SHADER", "1");
	ShaderMacro ps_macros;
	ps_macros.AddMacro("PIXEL_SHADER", "1");

	const ComPtr<ID3DBlob> vs = m_shader_cache.GetVertexShader(*source, vs_macros.GetPtr(), "vs_main");
	const ComPtr<ID3DBlob> vs_motion = m_shader_cache.GetVertexShader(*source, vs_macros.GetPtr(), "vs_motion");
	const ComPtr<ID3DBlob> ps_motion = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_motion");
	const ComPtr<ID3DBlob> ps_depth_copy = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_depth_copy");
	const ComPtr<ID3DBlob> ps_debug_motion = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_debug_motion");
	const ComPtr<ID3DBlob> ps_debug_depth = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_debug_depth");
	const ComPtr<ID3DBlob> ps_debug_source = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_debug_source");
	if (!vs || !vs_motion || !ps_motion || !ps_depth_copy || !ps_debug_motion || !ps_debug_depth || !ps_debug_source)
		return false;

	D3D12::GraphicsPipelineBuilder gpb;
	gpb.SetRootSignature(m_utility_root_signature.get());
	gpb.AddVertexAttribute("POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0);
	gpb.AddVertexAttribute("TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16);
	gpb.AddVertexAttribute("COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 28);
	gpb.SetPrimitiveTopologyType(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
	gpb.SetNoCullRasterizationState();
	gpb.SetNoBlendingState();
	gpb.SetNoStencilState();
	gpb.SetVertexShader(vs.get());

	// Motion vector pass: PS2 depth is "bigger = closer", the buffer is cleared to 0. Its own vertex layout
	// (GSMotionVectors::OutVertex, GS pixels mapped in the vertex shader).
	{
		D3D12::GraphicsPipelineBuilder gpm;
		gpm.SetRootSignature(m_utility_root_signature.get());
		gpm.AddVertexAttribute("POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0);
		gpm.AddVertexAttribute("TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8);
		gpm.AddVertexAttribute("TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 16);
		gpm.AddVertexAttribute("COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 20);
		gpm.SetPrimitiveTopologyType(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
		gpm.SetNoCullRasterizationState();
		gpm.SetNoBlendingState();
		gpm.SetNoStencilState();
		gpm.SetVertexShader(vs_motion.get());
		gpm.SetPixelShader(ps_motion.get());
		gpm.SetRenderTarget(0, DXGI_FORMAT_R16G16B16A16_FLOAT);
		gpm.SetDepthStencilFormat(DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
		for (u32 depth_test = 0; depth_test < 2; depth_test++)
		{
			gpm.SetDepthState(true, true, depth_test ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_ALWAYS);
			m_fg_motion_pipelines[depth_test] = gpm.Create(m_device.get(), m_shader_cache, false);
			if (!m_fg_motion_pipelines[depth_test])
				return false;
			D3D12::SetObjectName(m_fg_motion_pipelines[depth_test].get(), "FrameGen motion vector pipeline");
		}
	}
	gpb.SetPixelShader(ps_motion.get());

	gpb.SetDepthStencilFormat(DXGI_FORMAT_UNKNOWN);
	gpb.SetNoDepthTestState();

	gpb.SetPixelShader(ps_depth_copy.get());
	gpb.SetRenderTarget(0, DXGI_FORMAT_R32_FLOAT);
	m_fg_depth_copy_pipeline = gpb.Create(m_device.get(), m_shader_cache, false);
	if (!m_fg_depth_copy_pipeline)
		return false;

	// Hole filling: RGBA16F like the motion texture; pull/apply blend under what is known (dst.a = 1).
	{
		const char* names[4] = {"ps_fill_down0", "ps_fill_down", "ps_fill_pull", "ps_fill_apply"};
		gpb.SetRenderTarget(0, DXGI_FORMAT_R16G16B16A16_FLOAT);
		for (int i = 0; i < 4; i++)
		{
			const ComPtr<ID3DBlob> ps = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), names[i]);
			if (!ps)
				return false;
			gpb.SetPixelShader(ps.get());
			if (i >= 2)
				gpb.SetBlendState(0, true, D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD,
					D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD);
			else
				gpb.SetNoBlendingState();
			m_fg_fill_pipelines[i] = gpb.Create(m_device.get(), m_shader_cache, false);
			if (!m_fg_fill_pipelines[i])
				return false;
		}
		gpb.SetNoBlendingState();
		// Per-pixel camera motion. Optional: without it the CPU keeps the per-vertex camera motion.
		if (const ComPtr<ID3DBlob> ps = m_shader_cache.GetPixelShader(*source, ps_macros.GetPtr(), "ps_camera"))
		{
			gpb.SetPixelShader(ps.get());
			m_fg_camera_pipeline = gpb.Create(m_device.get(), m_shader_cache, false);
		}
	}

	gpb.SetRenderTarget(0, DXGI_FORMAT_R8G8B8A8_UNORM);
	gpb.SetPixelShader(ps_debug_motion.get());
	m_fg_debug_pipelines[0] = gpb.Create(m_device.get(), m_shader_cache, false);
	gpb.SetPixelShader(ps_debug_depth.get());
	m_fg_debug_pipelines[1] = gpb.Create(m_device.get(), m_shader_cache, false);
	gpb.SetPixelShader(ps_debug_source.get());
	m_fg_debug_pipelines[2] = gpb.Create(m_device.get(), m_shader_cache, false);
	return m_fg_debug_pipelines[0] && m_fg_debug_pipelines[1] && m_fg_debug_pipelines[2];
}

bool GSDevice12::EnsureFrameGenTextures(int width, int height)
{
	if (m_fg_motion_tex && m_fg_motion_tex->GetWidth() == width && m_fg_motion_tex->GetHeight() == height)
		return true;

	m_fg_motion_tex.reset();
	m_fg_motion_raw.reset();
	m_fg_depth_ds.reset();
	m_fg_depth_tex.reset();
	m_fg_fill_levels.clear();

	m_fg_motion_tex.reset(CreateSurface(GSTexture::Usage::RenderTarget, width, height, 1, GSTexture::Format::ColorHDR));
	m_fg_motion_raw.reset(CreateSurface(GSTexture::Usage::RenderTarget, width, height, 1, GSTexture::Format::ColorHDR));
	m_fg_depth_ds.reset(CreateSurface(GSTexture::Usage::DepthStencil, width, height, 1, GSTexture::Format::DepthStencil));
	m_fg_depth_tex.reset(CreateSurface(GSTexture::Usage::RenderTarget, width, height, 1, GSTexture::Format::DepthColor));
	for (int w = width, h = height; w > 1 || h > 1;)
	{
		w = std::max(1, (w + 1) / 2);
		h = std::max(1, (h + 1) / 2);
		m_fg_fill_levels.emplace_back(CreateSurface(GSTexture::Usage::RenderTarget, w, h, 1, GSTexture::Format::ColorHDR));
		if (!m_fg_fill_levels.back())
		{
			m_fg_fill_levels.clear(); // no filling, the rest still works
			break;
		}
	}
	if (!m_fg_motion_tex || !m_fg_depth_ds || !m_fg_depth_tex)
	{
		Console.Error("D3D12: Failed to create %dx%d frame generation textures.", width, height);
		m_fg_motion_tex.reset();
		m_fg_depth_ds.reset();
		m_fg_depth_tex.reset();
		return false;
	}
	return true;
}

void GSDevice12::FillMotionHoles(GSTexture12* motion, const GSVector4& game_rect)
{
	if (m_fg_fill_levels.empty() || !m_fg_fill_pipelines[3])
		return;
	GL_PUSH("FrameGen motion hole filling");
	const GSVector4 full(0.0f, 0.0f, 1.0f, 1.0f);
	const auto rect = [](GSTexture* t) {
		return GSVector4(0.0f, 0.0f, static_cast<float>(t->GetWidth()), static_cast<float>(t->GetHeight()));
	};
	const size_t n = m_fg_fill_levels.size();
	// Push: down to 1x1.
	for (size_t i = 0; i < n; i++)
	{
		GSTexture12* const src = (i == 0) ? motion : static_cast<GSTexture12*>(m_fg_fill_levels[i - 1].get());
		GSTexture12* const dst = static_cast<GSTexture12*>(m_fg_fill_levels[i].get());
		DoStretchRect(src, full, dst, rect(dst), m_fg_fill_pipelines[(i == 0) ? 0 : 1].get(), (i == 0) ? Nearest : Biln, true);
		EndRenderPass();
	}
	// Pull: each level takes the coarser one where it knows nothing (blend, keeps its own contents).
	for (size_t i = n - 1; i-- > 0;)
	{
		GSTexture12* const src = static_cast<GSTexture12*>(m_fg_fill_levels[i + 1].get());
		GSTexture12* const dst = static_cast<GSTexture12*>(m_fg_fill_levels[i].get());
		DoStretchRect(src, full, dst, rect(dst), m_fg_fill_pipelines[2].get(), Biln, false);
		EndRenderPass();
	}
	// ps_fill_apply leaves the pixels outside the game image alone (no rect: the whole window).
	const GSVector4 gr = (game_rect.z > game_rect.x && game_rect.w > game_rect.y) ? game_rect : GSVector4(-1e9f, -1e9f, 1e9f, 1e9f);
	const float cb[4] = {gr.x, gr.y, gr.z, gr.w};
	SetUtilityRootSignature();
	SetUtilityPushConstants(cb, sizeof(cb));
	DoStretchRect(static_cast<GSTexture12*>(m_fg_fill_levels[0].get()), full, motion, rect(motion),
		m_fg_fill_pipelines[3].get(), Biln, false);
	EndRenderPass();
}

void GSDevice12::DestroyFrameGenResources()
{
	m_fg_motion_tex.reset();
	m_fg_motion_raw.reset();
	m_fg_camera_pipeline.reset();
	m_fg_fill_levels.clear();
	for (auto& p : m_fg_fill_pipelines)
		p.reset();
	m_fg_depth_ds.reset();
	m_fg_depth_tex.reset();
	m_fg_inputs_valid = false;
	for (auto& p : m_fg_motion_pipelines)
		p.reset();
	for (auto& p : m_fg_debug_pipelines)
		p.reset();
	m_fg_depth_copy_pipeline.reset();
}

void GSDevice12::SetFrameGenInputs(const GSMotionVectors::Output& mv, const GSVector4& draw_rect)
{
	m_fg_inputs_valid = false;

	// Log each distinct reason for skipping only once in a row, so the log stays readable.
	static const char* s_last_skip = nullptr;
	const auto skip = [](const char* why) {
		if (s_last_skip != why)
			GSFrameGenLog::Write("[dev] inputs skipped: %s", why);
		s_last_skip = why;
	};

	const bool want_debug = GSMotionVectors::IsInputDebugView(GSConfig.FrameGenDebugView);
	if (!IsXeFGActive() && !want_debug)
		return skip(m_xefg ? "XeFG not active (see init lines above)" : "XeFG not initialized and debug view off");
	if (!m_fg_motion_pipelines[0])
		return skip("motion vector pipelines failed to compile");
	if (!m_swap_chain)
		return skip("no swap chain");

	const int width = static_cast<int>(GetWindowWidth());
	const int height = static_cast<int>(GetWindowHeight());
	if (width <= 0 || height <= 0 || !EnsureFrameGenTextures(width, height))
		return skip("window size is zero or texture creation failed");
	s_last_skip = nullptr;

	XeFGBeginFrame();

	GSTexture12* const motion = static_cast<GSTexture12*>(m_fg_motion_tex.get());
	GSTexture12* const ds = static_cast<GSTexture12*>(m_fg_depth_ds.get());
	GSTexture12* const depth = static_cast<GSTexture12*>(m_fg_depth_tex.get());
	const GSVector4i full_rc(0, 0, width, height);

	GL_PUSH("FrameGen inputs (%u/%u draws matched)", mv.matched_draws, mv.total_draws);

	// Per-pixel camera: rasterize into the raw texture, ps_camera resolves it into the motion texture (step 1a).
	GSTexture12* const raw = static_cast<GSTexture12*>(m_fg_motion_raw.get());
	const bool pixel_camera = mv.valid && mv.pixel_camera && m_fg_camera_pipeline && raw;
	GSTexture12* const raster = pixel_camera ? raw : motion;

	// 1. Rasterize motion vectors + depth.
	EndRenderPass();
	OMSetRenderTargets(raster, nullptr, ds, full_rc);
	raster->SetState(GSTexture::State::Dirty);
	ds->SetState(GSTexture::State::Dirty);
	BeginRenderPass(D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE,
		D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE,
		D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS, D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS,
		GSVector4::zero(), 0.0f, 0);

	if (mv.valid)
	{
		SetUtilityRootSignature();
		SetUtilityTexture(m_null_texture.get(), m_point_sampler_cpu);
		SetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		// GS pixel -> window pixel (affine per axis) -> NDC, for vs_motion.
		const GSVector4& m = mv.gs_to_window;
		const float w = static_cast<float>(width), h = static_cast<float>(height);
		const float cb[8] = {2.0f * m.x / w, -2.0f * m.y / h, 2.0f * m.z / w - 1.0f, 1.0f - 2.0f * m.w / h, m.x, m.y, 0.0f, 0.0f};
		SetUtilityPushConstants(cb, sizeof(cb));

		// Upload in chunks so a huge frame can't overflow the vertex stream buffer.
		constexpr u32 MAX_VERTICES_PER_DRAW = 3 * 16384;
		for (const GSMotionVectors::OutBatch& batch : mv.batches)
		{
			SetPipeline(m_fg_motion_pipelines[batch.depth_test ? 1 : 0].get());
			for (u32 done = 0; done < batch.vertex_count; done += MAX_VERTICES_PER_DRAW)
			{
				const u32 count = std::min(MAX_VERTICES_PER_DRAW, batch.vertex_count - done);
				// Not IASetVertexBuffer: its non-temporal copy needs 16-byte aligned addresses, and a 24-byte stride
				// doesn't give them. 48 = lcm(24, 16) keeps the offset a whole number of vertices.
				constexpr u32 stride = sizeof(GSMotionVectors::OutVertex);
				const u32 size = stride * count;
				if (!m_vertex_stream_buffer.ReserveMemory(size, 48))
				{
					ExecuteCommandListAndRestartRenderPass(false, "Uploading motion vertices");
					SetUtilityRootSignature(); // the new command list has no root signature or constants
					SetUtilityPushConstants(cb, sizeof(cb));
					if (!m_vertex_stream_buffer.ReserveMemory(size, 48))
						pxFailRel("Failed to reserve space for motion vertices");
				}
				m_vertex.start = m_vertex_stream_buffer.GetCurrentOffset() / stride;
				m_vertex.count = count;
				SetVertexBuffer(m_vertex_stream_buffer.GetGPUPointer(), m_vertex_stream_buffer.GetSize(), stride);
				std::memcpy(m_vertex_stream_buffer.GetCurrentHostPointer(), &mv.vertices[batch.first_vertex + done], size);
				m_vertex_stream_buffer.CommitMemory(size);
				if (ApplyUtilityState())
					DrawPrimitive();
			}
		}
	}
	EndRenderPass();

	// 1a. Camera motion per pixel from the rho the camera-estimated vertices carry.
	if (pixel_camera)
	{
		GL_PUSH("FrameGen per-pixel camera motion");
		struct alignas(16)
		{
			float params[4];
			float rows[12];
			float map[4];
		} cb = {};
		std::memcpy(cb.rows, mv.cam_model, sizeof(cb.rows));
		cb.map[0] = mv.gs_to_window.x;
		cb.map[1] = mv.gs_to_window.y;
		cb.map[2] = mv.gs_to_window.z;
		cb.map[3] = mv.gs_to_window.w;
		SetUtilityRootSignature();
		SetUtilityPushConstants(&cb, sizeof(cb));
		motion->SetState(GSTexture::State::Dirty);
		DoStretchRect(raw, GSVector4(0.0f, 0.0f, 1.0f, 1.0f), motion, GSVector4(full_rc), m_fg_camera_pipeline.get(), Nearest, true);
		EndRenderPass();
	}

	// 1b. Motion for the pixels without one (see ps_fill_down0).
	if (mv.valid)
		FillMotionHoles(motion, mv.fb_window_rect);
	// 2. Depth buffer -> R32F (XeFG and the debug view want a plain color texture).
	DoStretchRect(ds, GSVector4(0.0f, 0.0f, 1.0f, 1.0f), depth, GSVector4(full_rc), m_fg_depth_copy_pipeline.get(),
		Nearest, true);
	EndRenderPass();

	// 3. Hand everything to XeFG for the next present.
#ifdef ENABLE_XEFG
	if (IsXeFGActive())
	{
		// Interpolation area = game image inside the window (letterboxing).
		const GSVector4i area = GSVector4i(draw_rect).rintersect(full_rc);
		if (area.rempty())
			GSFrameGenLog::Write("[dev] draw_rect (%.0f,%.0f,%.0f,%.0f) is outside the %dx%d window, not tagging",
				draw_rect.x, draw_rect.y, draw_rect.z, draw_rect.w, width, height);
		else
		{
			motion->TransitionToState(GSTexture12::ResourceState::CopySrc);
			depth->TransitionToState(GSTexture12::ResourceState::CopySrc);

			XeFGTagFrame(motion->GetResource(), depth->GetResource(), area,
				mv.reset_history || !mv.valid);
		}
	}
#endif

	// The debug view samples these during the present pass, where we can't transition.
	motion->TransitionToState(GSTexture12::ResourceState::PixelShaderResource);
	depth->TransitionToState(GSTexture12::ResourceState::PixelShaderResource);
	m_fg_inputs_valid = true;
}

bool GSDevice12::PresentFrameGenDebug(const GSVector4& draw_rect, u32 mode)
{
	if (!m_fg_inputs_valid || mode < 1 || mode > 3 || !m_fg_debug_pipelines[mode - 1])
		return false;

	GSTexture12* const src = static_cast<GSTexture12*>((mode == 2) ? m_fg_depth_tex.get() : m_fg_motion_tex.get());
	if (!src || src->GetResourceState() != GSTexture12::ResourceState::PixelShaderResource)
		return false;

	// Full saturation at 32 px of motion per frame.
	const float params[4] = {1.0f / 32.0f, 0.0f, 0.0f, 0.0f};
	SetUtilityRootSignature();
	SetUtilityPushConstants(params, sizeof(params));

	const GSVector4 size(static_cast<float>(src->GetWidth()), static_cast<float>(src->GetHeight()));
	DoStretchRect(src, draw_rect / size.xyxy(), nullptr, draw_rect, m_fg_debug_pipelines[mode - 1].get(), Nearest, true);
	return true;
}

// ------------------------------------------------------------------------------------------------
// XeFG / XeLL
// ------------------------------------------------------------------------------------------------

#ifdef ENABLE_XEFG

// Dynamic multiplier: XeFG is set up for 2x, the target is under 3x. Outlives the device.
static bool s_dynamic_two = false;

struct GSDevice12::XeFGState
{
	xell_context_handle_t xell = nullptr;
	xefg_swapchain_handle_t ctx = nullptr;
	ComPtr<ID3D12Heap> buffer_heap;  // external temp memory for XeFG, like the SDK sample
	ComPtr<ID3D12Heap> texture_heap;
	bool active = false;          // proxy swap chain in use and frame generation enabled
	bool frame_started = false;   // XeLL simulation/render markers emitted for frame_id
	bool tagged = false;          // inputs tagged for frame_id
	bool tagged_reset = false;    // tagged with resetHistory set
	u32 frame_id = 0;
	u32 max_supported = 1;
	u32 max_interpolated = 1;     // max generated frames per rendered frame supported on this GPU
	u32 applied_interpolated = 0; // value last passed to xefgSwapChainSetNumInterpolatedFrames
	u8 applied_debug_view = 0xFF; // GSConfig.FrameGenDebugView last applied to the SDK debug features

	// Statistics for framegen.log, reset every second.
	std::chrono::steady_clock::time_point stats_start = std::chrono::steady_clock::now();
	u32 stat_presents = 0;        // application presents
	u32 stat_displayed = 0;       // sum of framesPresented (real + generated)
	u32 stat_tagged = 0;
	u32 stat_reset = 0;
	u32 stat_untagged = 0;
	u32 stat_fg_enabled = 0;      // presents where isFrameGenEnabled was set
	u32 stat_status_fail = 0;
	s32 last_fg_result = 0;
	s32 last_present_hr = 0;

	// Present pacing (application presents), reset every second.
	std::chrono::steady_clock::time_point last_present_time{};
	double interval_sum = 0.0, interval_sq = 0.0, interval_max = 0.0, interval_min = 1e9;
	u32 interval_count = 0;
	u32 interval_long = 0; // intervals more than 1.5x the mean of the previous second
	double interval_prev_mean = 0.0;
};

// ---------------------------------------------------------------------------------------------
// fg-exp: multi frame generation unlock for non-Intel GPUs.
// Ported from the OptiScaler fork by Coldwood1026 (OptiScaler/proxies/XeFGUnlock.h, GPL-3.0,
// modified 2026-09-11, https://github.com/Dedushque/OptiScaler/pull/1). libxess_fg.dll reports a
// single generated frame on non-Intel adapters because of a build check, not a hardware query. These
// five patches to the mapped image (never the file on disk) lift it. Offsets are for libxess_fg.dll
// 1.3.1.78 (XeSS SDK 3.0.2); every byte is compared before writing and the whole set is rolled back
// on any mismatch, so another build simply stays at 2x. Above 2x the SDK presents each burst of
// generated frames back to back; OptiScaler's separate pacing hooks are not ported. Needs proper
// testing: image quality and pacing at 3x+ on NVIDIA/AMD.
// ---------------------------------------------------------------------------------------------
namespace XeFGUnlock
{
	static constexpr u32 KNOWN_BUILD_STAMP = 0x69CB0F4D;
	static constexpr u32 KNOWN_SIZE_OF_IMAGE = 0x015ED000;

	static bool s_failed = false; // byte checks failed once: unknown build, never try again
	static u32 s_unlocked = 0;    // max generated frames currently patched in, 0 = stock

	struct Done
	{
		u8* dst;
		const u8* original;
		u32 size;
	};
	static Done s_done[5] = {};
	static u32 s_done_count = 0;

	static void WriteRaw(u8* dst, const u8* bytes, u32 size)
	{
		DWORD old_protect = 0;
		if (!VirtualProtect(dst, size, PAGE_EXECUTE_READWRITE, &old_protect))
			return;
		std::memcpy(dst, bytes, size);
		FlushInstructionCache(GetCurrentProcess(), dst, size);
		DWORD ignored = 0;
		VirtualProtect(dst, size, old_protect, &ignored);
	}

	static std::string ToHex(const u8* bytes, u32 size)
	{
		std::string out;
		for (u32 i = 0; i < size; i++)
			out += StringUtil::StdStringFromFormat(i ? " %02X" : "%02X", bytes[i]);
		return out;
	}

	/// Restores the original bytes: XeFG behaves exactly as shipped again.
	static void Revert()
	{
		XeFGPacing::Uninstall(); // its thunks are not part of the five patches
		for (u32 i = s_done_count; i-- > 0;)
			WriteRaw(s_done[i].dst, s_done[i].original, s_done[i].size);
		if (s_done_count)
			GSFrameGenLog::Write("[unlock] reverted %u patch(es), XeFG is stock (2x)", s_done_count);
		s_done_count = 0;
		s_unlocked = 0;
	}

	/// 2x: only the known build of the library.
	static void Observe()
	{
		HMODULE module = LoadLibraryW(L"libxess_fg.dll");
		if (!module || s_failed)
			return;
		u8* const base = reinterpret_cast<u8*>(module);
		const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
		if (nt->OptionalHeader.SizeOfImage == KNOWN_SIZE_OF_IMAGE)
			XeFGPacing::InstallObserver(base);
	}

	/// Patches the loaded libxess_fg.dll so it reports and allows max_generated frames, or reverts the
	/// patches for max_generated <= 1. Must run before the XeFG context is created: the patched
	/// defaults make XeFG generate max_generated frames regardless of the init parameters, and an MFG
	/// setup cannot switch down to one frame. Returns the unlocked maximum, or 0.
	static u32 Apply(u32 max_generated)
	{
		if (s_unlocked == max_generated)
			return s_unlocked;
		Revert();
		if (max_generated <= 1 || s_failed)
			return 0;

		// Delay-loaded: map it now so it can be patched before the first xefgSwapChain call.
		HMODULE module = LoadLibraryW(L"libxess_fg.dll");
		if (!module)
		{
			GSFrameGenLog::Write("[unlock] libxess_fg.dll could not be loaded");
			return 0;
		}

		u8* const base = reinterpret_cast<u8*>(module);
		const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
			return 0;
		const IMAGE_NT_HEADERS* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE)
			return 0;
		const IMAGE_SECTION_HEADER* text = nullptr;
		const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
		for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, section++)
		{
			if (std::strncmp(reinterpret_cast<const char*>(section->Name), ".text", IMAGE_SIZEOF_SHORT_NAME) == 0)
				text = section;
		}
		if (!text)
			return 0;

		const bool known = (nt->FileHeader.TimeDateStamp == KNOWN_BUILD_STAMP && nt->OptionalHeader.SizeOfImage == KNOWN_SIZE_OF_IMAGE);
		GSFrameGenLog::Write("[unlock] libxess_fg.dll build %08X size %X: %s", nt->FileHeader.TimeDateStamp,
			nt->OptionalHeader.SizeOfImage, known ? "known build (SDK 3.0.2)" : "unknown build, relying on byte checks");

		static const u8 u1_old[] = {0x0F, 0x85, 0xCC, 0x00, 0x00, 0x00};
		static const u8 u1_new[] = {0xE9, 0xCD, 0x00, 0x00, 0x00, 0x90};
		static const u8 u2_old[] = {0x74, 0x09};
		static const u8 u2_new[] = {0xEB, 0x06};
		static const u8 u3_old[] = {0xBB, 0x03, 0x00, 0x00, 0x00};
		static const u8 u3_new[] = {0xBB, 0x00, 0x00, 0x00, 0x00};
		static const u8 u4_old[] = {0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
		static const u8 u4_new[] = {0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
		static const u8 u5_old[] = {0xB8, 0x01, 0x00, 0x00, 0x00};
		static const u8 u5_new[] = {0xB8, 0x00, 0x00, 0x00, 0x00};

		struct Patch
		{
			u32 rva;
			const u8* expected;
			const u8* replacement;
			u32 size;
			s32 imm_offset; // offset of an imm32 that receives max_generated, -1 = none
			const char* name;
		};
		// U4/U5 byte sequences occur many times in .text: they must be applied by RVA only.
		const Patch patches[] = {
			{0x20DA4F, u1_old, u1_new, sizeof(u1_old), -1, "U1 frame count fallback (XeLL version)"},
			{0x1A5DE4, u2_old, u2_new, sizeof(u2_old), -1, "U2 MFG model downgrade"},
			{0x1A517D, u3_old, u3_new, sizeof(u3_old), 1, "U3 default ceiling"},
			{0x1A45C2, u4_old, u4_new, sizeof(u4_old), 6, "U4 override clamp"},
			{0x20973B, u5_old, u5_new, sizeof(u5_old), 1, "U5 reported maximum"},
		};

		static_assert(std::size(patches) == std::size(s_done));
		const auto rollback = [&]() {
			Revert();
			s_failed = true;
			GSFrameGenLog::Write("[unlock] rolled back, XeFG stays at 2x");
		};

		for (const Patch& p : patches)
		{
			const u32 start = text->VirtualAddress, end = start + text->Misc.VirtualSize;
			if (p.rva < start || p.rva + p.size > end)
			{
				GSFrameGenLog::Write("[unlock] %s at %X is outside .text", p.name, p.rva);
				rollback();
				return 0;
			}
			u8* const dst = base + p.rva;
			if (std::memcmp(dst, p.expected, p.size) != 0)
			{
				GSFrameGenLog::Write("[unlock] %s at %X has unexpected bytes (%s)", p.name, p.rva, ToHex(dst, p.size).c_str());
				rollback();
				return 0;
			}
			u8 buffer[16] = {};
			std::memcpy(buffer, p.replacement, p.size);
			if (p.imm_offset >= 0)
				std::memcpy(buffer + p.imm_offset, &max_generated, sizeof(u32)); // little endian imm32
			WriteRaw(dst, buffer, p.size);
			if (std::memcmp(dst, buffer, p.size) != 0)
			{
				GSFrameGenLog::Write("[unlock] %s at %X failed write verification", p.name, p.rva);
				rollback();
				return 0;
			}
			s_done[s_done_count++] = {dst, p.expected, p.size};
			GSFrameGenLog::Write("[unlock] %s at %X -> %s", p.name, p.rva, ToHex(dst, p.size).c_str());
		}

		s_unlocked = max_generated;
		GSFrameGenLog::Write("[unlock] %u of %zu patches applied, multi frame generation up to %ux", s_done_count,
			std::size(patches), max_generated + 1);

		// Above 2x XeFG presents a burst of generated frames back to back; this spreads them out
		// (XeFGPacing.h). Independent of the patches above, and harmless if it fails.
		XeFGPacing::Install(base);
		XeFGPacing::g_nudgeFrameLimiter = [](int64_t ns) { VMManager::Internal::NudgeFrameLimiter(ns); };
		return s_unlocked;
	}
} // namespace XeFGUnlock

static const char* XeFGResultName(s32 r)
{
	switch (r)
	{
		case 2: return "WARNING_OLD_DRIVER";
		case 3: return "WARNING_TOO_FEW_FRAMES";
		case 4: return "WARNING_FRAMES_ID_MISMATCH";
		case 5: return "WARNING_MISSING_PRESENT_STATUS";
		case 6: return "WARNING_RESOURCE_SIZES_MISMATCH";
		case 0: return "SUCCESS";
		case -1: return "ERROR_UNSUPPORTED_DEVICE";
		case -2: return "ERROR_UNSUPPORTED_DRIVER";
		case -3: return "ERROR_UNINITIALIZED";
		case -4: return "ERROR_INVALID_ARGUMENT";
		case -5: return "ERROR_DEVICE_OUT_OF_MEMORY";
		case -6: return "ERROR_DEVICE";
		case -7: return "ERROR_NOT_IMPLEMENTED";
		case -8: return "ERROR_INVALID_CONTEXT";
		case -9: return "ERROR_OPERATION_IN_PROGRESS";
		case -10: return "ERROR_UNSUPPORTED";
		case -11: return "ERROR_CANT_LOAD_LIBRARY";
		case -12: return "ERROR_MISMATCH_INPUT_RESOURCES";
		case -13: return "ERROR_INCORRECT_OUTPUT_RESOURCES";
		case -14: return "ERROR_INCORRECT_INPUT_RESOURCES";
		case -15: return "ERROR_LATENCY_REDUCTION_UNSUPPORTED";
		case -16: return "ERROR_LATENCY_REDUCTION_FUNCTION_MISSING";
		case -17: return "ERROR_HRESULT_FAILURE";
		case -18: return "ERROR_DXGI_INVALID_CALL";
		case -19: return "ERROR_POINTER_STILL_IN_USE";
		case -20: return "ERROR_INVALID_DESCRIPTOR_HEAP";
		case -21: return "ERROR_WRONG_CALL_ORDER";
		case -1000: return "ERROR_UNKNOWN";
		default: return "?";
	}
}

static void LogSwapChainDesc(const char* what, IDXGISwapChain1* sc)
{
	DXGI_SWAP_CHAIN_DESC1 d = {};
	if (!sc || FAILED(sc->GetDesc1(&d)))
	{
		GSFrameGenLog::Write("[xefg] %s: GetDesc1 failed", what);
		return;
	}
	GSFrameGenLog::Write("[xefg] %s: %ux%u format=%u buffers=%u swap_effect=%u flags=0x%X scaling=%u alpha=%u", what,
		d.Width, d.Height, static_cast<u32>(d.Format), d.BufferCount, static_cast<u32>(d.SwapEffect), d.Flags,
		static_cast<u32>(d.Scaling), static_cast<u32>(d.AlphaMode));
}

static void XeFGLogCallback(const char* message, xefg_swapchain_logging_level_t level, void*)
{
	GSFrameGenLog::Write("[xefg-sdk L%d] %s", static_cast<int>(level), message);
	if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR)
		Console.Error("XeFG: %s", message);
	else if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING)
		Console.Warning("XeFG: %s", message);
	else
		DevCon.WriteLn("XeFG: %s", message);
}

static void XeLLLogCallback(const char* message, xell_logging_level_t level)
{
	GSFrameGenLog::Write("[xell-sdk L%d] %s", static_cast<int>(level), message);
	if (level >= XELL_LOGGING_LEVEL_WARNING)
		Console.Warning("XeLL: %s", message);
	else
		DevCon.WriteLn("XeLL: %s", message);
}

// PCSX2 sets the user's locale process-wide (std::locale::global(std::locale("")) in main), so on
// e.g. Spanish systems the decimal separator is a comma. That breaks XeFG's swap chain
// initialization with "Invalid internal state" (-1000), confirmed on an RTX 3090 with an
// es-AR locale. Use the classic "C" locale while XeFG initializes.
namespace
{
	struct ClassicLocaleScope
	{
		std::locale old_cpp;
		std::string old_c;
		ClassicLocaleScope()
		{
			const char* c = std::setlocale(LC_ALL, nullptr);
			old_c = c ? c : "C";
			old_cpp = std::locale::global(std::locale::classic());
			std::setlocale(LC_ALL, "C");
			GSFrameGenLog::Write("[xefg] locale '%s' -> 'C' for XeFG initialization", old_c.c_str());
		}
		~ClassicLocaleScope()
		{
			std::locale::global(old_cpp);
			std::setlocale(LC_ALL, old_c.c_str());
		}
	};
} // namespace

bool GSDevice12::XeFGPresentsWithVSync() const
{
	return m_xefg && m_xefg->ctx;
}

// The game's own frame rate at full speed: when Present blocks, the emulation slows down with it. 0 = unknown.
static float GetGameFPS()
{
	const GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
	if (st.app_fps < 10.0f)
		return 0.0f;
	const float speed = PerformanceMetrics::GetSpeed();
	const float fps = (speed > 20.0f) ? (st.app_fps * 100.0f / speed) : st.app_fps;
	for (const float common : {25.0f, 30.0f, 50.0f, 60.0f})
	{
		if (std::abs(fps - common) <= common * 0.08f)
			return common;
	}
	return fps;
}

// fg-exp: automatic multiplier. Frames are presented with vsync (see EndPresent), so the displayed rate
// rendered fps x multiplier must not go over the refresh rate, or Present blocks and the emulation slows
// down. With a fixed refresh rate the best multiplier also divides it evenly (every displayed frame lasts
// the same number of refreshes: 60 x 3 = 180 Hz, 30 x 4 = 120 Hz). With VRR, the largest one that stays a
// bit under the maximum refresh. Re-evaluated once per second and changed only after the same answer three
// times in a row. Needs proper testing on more displays.
u32 GSDevice12::XeFGAutoInterpolations()
{
	// XeFG initialized for several generated frames can't go back to one ("Invalid internal state", then it
	// disables itself for good), so in that setup the automatic choice stays at 3x or more. Until the first
	// decision the value set at attach is kept. Reset when the swap chain is attached again.
	static const void* s_ctx = nullptr;
	static u64 s_last_eval = 0;
	static u32 s_current = 0, s_candidate = 0, s_agree = 0;
	if (s_ctx != m_xefg)
	{
		s_ctx = m_xefg;
		s_last_eval = 0;
		s_current = s_candidate = s_agree = 0;
	}
	const u32 min_interp = (m_xefg->max_interpolated > 1) ? 2u : 1u;
	// Until the first decision: the lowest setting, which can't push the displayed rate over the refresh rate
	// (starting at the maximum blocked Present, slowed the game down, and the slower game then "fit").
	const auto result = [&]() { return std::clamp(s_current ? s_current : min_interp, min_interp, m_xefg->max_interpolated); };

	const u64 now = Common::Timer::GetCurrentValue();
	if (s_last_eval != 0 && Common::Timer::ConvertValueToSeconds(now - s_last_eval) < 1.0)
		return result();
	s_last_eval = now;

	const GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
	const float refresh = st.display_refresh_hz;
	const float fps = GetGameFPS();
	if (fps <= 0.0f || refresh < 30.0f)
		return result();

	const u32 max_mult = m_xefg->max_interpolated + 1;
	u32 pick = 2;
	u32 fits = 2, even = 0, vrr_fit = 0;
	for (u32 m = 2; m <= max_mult; m++)
	{
		const float shown = fps * static_cast<float>(m);
		if (shown <= refresh * 0.95f)
			vrr_fit = m;
		if (shown > refresh * 1.01f)
			break;
		fits = m;
		const float periods = refresh / shown;
		if (std::abs(periods - std::round(periods)) < 0.03f)
			even = m;
	}
	// With VRR the largest multiplier a bit under the maximum refresh, unless a whole fraction of the refresh rate
	// is at least as high (60 fps x 3 on 180 Hz): that one is shown on the fixed grid (see UpdateVrrState).
	if (VrrUsable() && vrr_fit > even)
		pick = vrr_fit;
	else
		pick = even ? even : fits;

	const u32 want = pick - 1;
	s_agree = (want == s_candidate) ? (s_agree + 1) : 1;
	s_candidate = want;
	// Over the refresh rate in fullscreen, Present blocks and the game runs slow (25 -> 60 fps at 6x: 60% speed for
	// 4 seconds): lower it right away. Raising it waits for the three answers.
	const bool over = want < result() && st.app_fps * static_cast<float>(result() + 1) > refresh * 0.97f &&
	                  fps * static_cast<float>(result() + 1) > refresh * 1.05f;
	// Raising an existing choice takes 10 seconds at the lower rate: a short scene at 30 fps (a replay, a crash camera)
	// went to 6x, and the return to 60 fps ran at 50% speed until it was lowered again. Needs proper testing.
	if (s_agree >= ((s_current != 0 && want > s_current) ? 10u : 3u) || over)
		s_current = s_candidate;
	return result();
}

// fg-exp: dynamic multiplier. Called before every present: the displayed rate stays near the target while the game's rate
// fluctuates (a 60 fps game that drops to 45 or 30, or one that mixes frame times), where the automatic choice keeps one
// multiplier for the whole game. The rate is the real one, over the last third of a second, with the time Present
// blocked taken out: a multiplier that is too high slows the game down, and counting that would keep it too high.
// XeFG's guide asks to change the count rarely: measured, the change takes 0.01 ms (2.4 ms the first time) and more than
// 1000 changes in 34 s gave no error. Needs proper testing.
// fg-exp: the last present of a burst is a copy of the rendered frame out of the application's back buffer, and it comes
// as many frames after it was drawn as there are back buffers: when the game is early, this frame's drawing lands on that
// buffer before the copy and the burst ends with a frame from the future. More buffers only make the delay longer. Present waits for the burst anyway, so wait for it before
// submitting the drawing instead. Needs proper testing.
double GSDevice12::XeFGWaitForBurst()
{
	if (!m_xefg || !m_xefg->active || !XeFGPacing::g_burstOpen.load(std::memory_order_acquire))
		return 0.0;
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	XeFGPacing::g_appPresentQpc.store(t.QuadPart, std::memory_order_relaxed);
	XeFGPacing::g_burstWaits++;
	const u64 t0 = Common::Timer::GetCurrentValue();
	double ms = 0.0;
	while (XeFGPacing::g_burstOpen.load(std::memory_order_acquire))
	{
		ms = Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - t0);
		if (ms > 25.0) // a burst that was cut short
		{
			XeFGPacing::g_burstTimeouts++;
			XeFGPacing::g_burstOpen.store(false, std::memory_order_release);
			break;
		}
		if (ms < 4.0)
			SwitchToThread();
		else
			Sleep(1);
	}
	static u64 s_log = 0;
	if (Common::Timer::ConvertValueToSeconds(t0 - s_log) > 5.0)
	{
		s_log = t0;
		GSFrameGenLog::Write("[pacing] waits for the end of a burst before drawing: %u, timed out %u", XeFGPacing::g_burstWaits.load(), XeFGPacing::g_burstTimeouts.load());
	}
	return ms;
}

// Back buffers: each one over the first delays what is shown by a rendered frame; XeFGWaitForBurst, which needs the pacing hook,
// makes two safe. Needs proper testing on GPUs that cannot keep up.
u32 GSDevice12::XeFGBufferCount()
{
	return 2;
}

static void XeFGRequestSwapChain()
{
	Host::RunOnCPUThread([]() {
		if (!MTGS::IsOpen())
			return;
		MTGS::UpdateDisplayWindow();
	});
}

u32 GSDevice12::XeFGDynamicInterpolations()
{
	struct State
	{
		const void* ctx = nullptr;
		u64 last = 0;
		std::array<float, 64> ms = {};
		u32 n = 0;
		u32 current = 0; // multiplier
		std::array<float, 64> raw = {};
		u64 up_since = 0, down_since = 0, changed_at = 0, check_at = 0, pattern_at = 0, bad_until = 0;
		u32 bad = 0; // multiplier that didn't pay, not tried again until bad_until
		double backoff = 3.0;
		float before = 0.0f, pattern = 0.0f, acc = 0.0f;

		void fail(u32 m, u64 now)
		{
			bad = m;
			bad_until = now + Common::Timer::ConvertSecondsToValue(backoff);
			backoff = std::min(backoff * 2.0, 60.0);
		}
	};
	static State s;
	if (s.ctx != m_xefg)
	{
		s = State();
		s.ctx = m_xefg;
	}
	const u32 lo = (m_xefg->max_interpolated > 1) ? 3u : 2u; // initialized for more, XeFG can't go back to 2x
	const u32 hi = m_xefg->max_interpolated + 1;
	s.current = std::clamp(s.current, lo, hi); // the range changes when the swap chain is recreated for 2x or 3x+

	const u64 now = Common::Timer::GetCurrentValue();
	if (s.last != 0)
	{
		const float ms = static_cast<float>(Common::Timer::ConvertValueToMilliseconds(now - s.last));
		s.raw[s.n % s.raw.size()] = std::clamp(ms, 4.0f, 200.0f);
		// What Present held back beyond its normal 1 ms or so does not count as game time, but only when it slows the game
		// down: at full speed the wait is part of the frame (subtracting it there measured 67 fps in a 60 fps game).
		const bool slowed = PerformanceMetrics::GetSpeed() < 97.0f || XeFGPacing::g_blockMs > 6.0;
		const float held = slowed ? std::max(0.0f, static_cast<float>(XeFGPacing::g_blockMs) - 2.0f) : 0.0f;
		s.ms[s.n++ % s.ms.size()] = std::clamp(ms - held, 4.0f, 200.0f);
	}
	s.last = now;
	const GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
	const float refresh = st.display_refresh_hz;
	if (s.n < 8 || refresh < 30.0f)
		return s.current - 1;

	const auto since = [now](u64 t) { return Common::Timer::ConvertValueToMilliseconds(now - t); };
	float sum = 0.0f, raw_sum = 0.0f;
	u32 count = 0;
	for (; count < std::min<u32>(s.n, static_cast<u32>(s.ms.size())) && sum < 333.0f; count++)
	{
		sum += s.ms[(s.n - 1 - count) % s.ms.size()];
		raw_sum += s.raw[(s.n - 1 - count) % s.raw.size()];
	}
	const float raw_fps = static_cast<float>(count) * 1000.0f / raw_sum;
	// Never over the console's own rate: after a stall the frames that follow come closer together.
	const float max_fps = static_cast<float>(VMManager::GetFrameRate() * std::max(0.01f, VMManager::GetTargetSpeed()));
	const float fps = std::min(static_cast<float>(count) * 1000.0f / sum, std::max(max_fps, 20.0f));
	float target = (GSConfig.FrameGenTargetHz != 0) ? std::min<float>(GSConfig.FrameGenTargetHz, refresh) : refresh;
	// Fullscreen VRR: under the top of the range (nothing drops extra frames there, Present would block), unless a whole
	// multiplier lands right on the refresh rate (60 fps x 3 on 180 Hz, see g_ceiling).
	if (VrrUsable() && (m_vrr.nv_flags & 0x10) && std::abs(target / fps - std::round(target / fps)) > 0.05f)
		target = std::min(target, refresh * 0.95f);
	const float wanted_ratio = target / fps;

	// A target under 3x needs XeFG set up for one generated frame (2x): recreate the swap chain, after two seconds (five
	// to go back) and at most every ten, since it takes a moment. Needs proper testing with games that change rate often.
	static u64 s_since = 0, s_switched = 0;
	const bool other = s_dynamic_two ? wanted_ratio >= 2.95f : wanted_ratio < 2.75f;
	if (!other)
		s_since = 0;
	else if (s_since == 0)
		s_since = now;
	else if (Common::Timer::ConvertValueToSeconds(now - s_since) > (s_dynamic_two ? 5.0 : 2.0) &&
			 (s_switched == 0 || Common::Timer::ConvertValueToSeconds(now - s_switched) > 10.0))
	{
		s_since = 0;
		s_switched = now;
		s_dynamic_two = !s_dynamic_two;
		GSFrameGenLog::Write("[xefg] dynamic: %.1f fps for %.0f Hz, recreating the swap chain for %s", fps, target, s_dynamic_two ? "2x" : "3x and above");
		XeFGRequestSwapChain();
	}
	const float ratio = std::clamp(wanted_ratio, static_cast<float>(lo), static_cast<float>(hi));

	// FrameGenDynamicFractional: a target the rate doesn't divide (50 fps on 180 Hz) is reached by alternating two
	// multipliers, so that the average lands on it. The steps then differ (50 fps: 6.67 and 5.00 ms), which no pacing can
	// hide, so it is an option. The pattern stays for 0.75 s (short fractions, down to fifths), it must not follow the noise
	// of the measured rate, except when it would go over the target.
	if (GSConfig.FrameGenDynamicFractional)
	{
		if (s.pattern < 1.0f || s.pattern > ratio * 1.04f || since(s.pattern_at) > 750.0)
		{
			float best = std::floor(ratio + 0.06f);
			for (int den = 2; den <= 5; den++)
				best = std::max(best, std::floor((ratio + 0.02f) * den) / static_cast<float>(den));
			s.pattern = std::clamp(best, static_cast<float>(lo), static_cast<float>(hi));
			s.pattern_at = now;
		}
		XeFGPacing::g_fractional = s.pattern != std::floor(s.pattern);
		m_vrr.dynamic_shown = fps * s.pattern;
		s.acc += s.pattern + 0.0001f;
		const u32 m = static_cast<u32>(s.acc);
		s.acc -= static_cast<float>(m);
		s.current = std::clamp(m, lo, hi);
		s.up_since = s.down_since = s.check_at = 0;
		return s.current - 1;
	}
	s.pattern = 0.0f;
	XeFGPacing::g_fractional = false;

	// Whole multipliers: the largest one that doesn't go over the target (0.06 of slack: 59.94 fps on a 180 Hz display).
	// Holding a change before making it, checking it and undoing it is the idea of OptiScaler's dynamic MFG (PR 1220); the
	// code is our own. Going down is different here: when Present blocks, the emulator itself slows down.
	const u32 fit = std::clamp(static_cast<u32>(ratio + 0.06f), lo, hi);
	const auto set = [&](u32 m, const char* why) {
		GSFrameGenLog::Write("[xefg] dynamic: %ux -> %ux, %s (%.1f fps, target %.0f Hz, Present %.1f ms)", s.current, m, why, fps, target,
			XeFGPacing::g_blockMs);
		s.current = m;
		s.up_since = s.down_since = s.check_at = 0;
		s.changed_at = now;
	};
	if (fit < s.current)
	{
		s.up_since = 0;
		if (s.down_since == 0)
			s.down_since = now;
		const bool blocked = XeFGPacing::g_blockMs > 3.5 || (m_vrr.covers_monitor && fps * static_cast<float>(s.current) > refresh * 1.05f);
		// A small excess (a rate that sits on the border) isn't worth changing back and forth.
		const bool small_excess = ratio + 0.06f > static_cast<float>(s.current) - 0.06f;
		if (since(s.down_since) > (blocked ? 100.0 : small_excess ? 3000.0 : 1000.0))
		{
			const bool checking = s.check_at != 0;
			const u32 from = s.current;
			set(fit, blocked ? "Present blocks or over the refresh rate" : "over the target");
			if (checking && blocked)
				s.fail(from, now);
		}
	}
	else if (fit > s.current && since(s.changed_at) > 500.0 && !(s.current < s.bad && s.bad <= fit && now < s.bad_until))
	{
		s.down_since = 0;
		if (s.up_since == 0)
			s.up_since = now;
		else if (since(s.up_since) > 1000.0) // irregular games dip for a third of a second and come back
		{
			const float before = raw_fps * static_cast<float>(s.current);
			set(fit, "fits the target");
			s.before = before;
			s.check_at = now;
		}
	}
	else
	{
		s.up_since = s.down_since = 0;
	}
	// Did it pay? It must show more than before. If the game's own rate fell for other reasons this also undoes it, and
	// it is tried again after a while (3 s, then twice as long every time, up to a minute).
	if (s.check_at != 0 && since(s.check_at) > 1500.0)
	{
		const u32 from = s.current;
		const float after = raw_fps * static_cast<float>(s.current);
		s.check_at = 0;
		if (after < s.before * 1.02f && s.current > lo)
		{
			set(s.current - 1, "it showed no more frames");
			s.fail(from, now);
		}
		else if (from >= s.bad)
		{
			s.bad = 0;
			s.backoff = 3.0;
		}
	}
	m_vrr.dynamic_shown = fps * static_cast<float>(s.current);
	return s.current - 1;
}

void GSDevice12::XeFGTagFrame(ID3D12Resource* motion, ID3D12Resource* depth, const GSVector4i& area,
	bool reset_history)
{
	XeFGState* const state = m_xefg;
	if (!state || !state->active)
		return;

	ID3D12GraphicsCommandList* const cmdlist = GetCommandList().list4.get();

	const xefg_swapchain_2d_t base = {static_cast<u32>(area.x), static_cast<u32>(area.y)};
	const xefg_swapchain_2d_t size = {static_cast<u32>(area.width()), static_cast<u32>(area.height())};

	xefg_swapchain_d3d12_resource_data_t res = {};
	res.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;
	res.resourceBase = base;
	res.resourceSize = size;
	res.incomingState = D3D12_RESOURCE_STATE_COPY_SOURCE;

	res.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
	res.pResource = motion;
	xefg_swapchain_result_t r = xefgSwapChainD3D12TagFrameResource(state->ctx, cmdlist, state->frame_id, &res);

	res.type = XEFG_SWAPCHAIN_RES_DEPTH;
	res.pResource = depth;
	if (r >= 0)
		r = xefgSwapChainD3D12TagFrameResource(state->ctx, cmdlist, state->frame_id, &res);

	// Restrict interpolation to the game image (no resource needed for the back buffer tag).
	res.type = XEFG_SWAPCHAIN_RES_BACKBUFFER;
	res.pResource = nullptr;
	if (r >= 0)
		r = xefgSwapChainD3D12TagFrameResource(state->ctx, cmdlist, state->frame_id, &res);

	// We have no camera: motion vectors are complete screen-space velocities, so identity matrices.
	xefg_swapchain_frame_constant_data_t constants = {};
	for (int i = 0; i < 4; i++)
	{
		constants.viewMatrix[i * 5] = 1.0f;
		constants.projectionMatrix[i * 5] = 1.0f;
	}
	constants.motionVectorScaleX = 1.0f;
	constants.motionVectorScaleY = 1.0f;
	constants.resetHistory = reset_history ? 1u : 0u;
	// On non-Intel GPUs XeFG paces generated frames itself and can use this. With the MFG pacing
	// hooks it is the frame period minus the time the pacing blocked (their estimate of the render
	// time); otherwise the measured period between rendered frames. Needs proper testing.
	const double paced_ms = XeFGPacing::g_enabled ? XeFGPacing::RenderTimeMs() : 0.0;
	constants.frameRenderTime = static_cast<float>((paced_ms > 0.0) ? paced_ms : state->interval_prev_mean);
	XeFGPacing::NoteFedFrameTime(constants.frameRenderTime);
	if (r >= 0)
		r = xefgSwapChainTagFrameConstants(state->ctx, state->frame_id, &constants);

	if (r < 0)
	{
		Console.Warning("XeFG: tagging frame %u failed (%d).", state->frame_id, static_cast<int>(r));
		GSFrameGenLog::Write("[xefg] frame %u: tagging FAILED %d %s (area %d,%d %dx%d)", state->frame_id,
			static_cast<int>(r), XeFGResultName(r), area.x, area.y, area.width(), area.height());
	}
	else
	{
		state->tagged = true;
		state->tagged_reset = reset_history;
		state->stat_tagged++;
		state->stat_reset += reset_history ? 1 : 0;
		if (state->frame_id < 30 || r != XEFG_SWAPCHAIN_RESULT_SUCCESS)
			GSFrameGenLog::Write("[xefg] frame %u: tagged mv+depth+backbuffer area %d,%d %dx%d reset=%d result=%d %s",
				state->frame_id, area.x, area.y, area.width(), area.height(), reset_history ? 1 : 0, static_cast<int>(r),
				XeFGResultName(r));
	}
}

void GSDevice12::XeFGInitialize()
{
	if (!GSConfig.FrameGeneration || m_xefg)
		return;

	// The SDK DLLs are delay-loaded; check they are present before touching any import.
	HMODULE fg_dll = LoadLibraryW(L"libxess_fg.dll");
	HMODULE ll_dll = LoadLibraryW(L"libxell.dll");
	{
		wchar_t fg_path[MAX_PATH] = {}, ll_path[MAX_PATH] = {};
		if (fg_dll)
			GetModuleFileNameW(fg_dll, fg_path, MAX_PATH);
		if (ll_dll)
			GetModuleFileNameW(ll_dll, ll_path, MAX_PATH);
		GSFrameGenLog::Write("[xefg] init: adapter='%s' vendor=0x%04X vsync_mode=%d exclusive_fs=%d tearing_supported=%d",
			m_name.c_str(), GetAdapterVendorID(), static_cast<int>(m_vsync_mode), m_is_exclusive_fullscreen ? 1 : 0,
			m_allow_tearing_supported ? 1 : 0);
		GSFrameGenLog::Write("[xefg] init: libxess_fg.dll=%s", fg_dll ? StringUtil::WideStringToUTF8String(fg_path).c_str() : "NOT FOUND");
		GSFrameGenLog::Write("[xefg] init: libxell.dll=%s", ll_dll ? StringUtil::WideStringToUTF8String(ll_path).c_str() : "NOT FOUND");
	}
	if (!fg_dll || !ll_dll)
	{
		Host::ReportErrorAsync("Frame Generation", "libxess_fg.dll / libxell.dll not found next to the executable. "
		                                           "Frame generation is disabled.");
		return;
	}

	m_xefg = new XeFGState();
	xell_result_t lr = xellD3D12CreateContext(m_device.get(), &m_xefg->xell);
	GSFrameGenLog::Write("[xefg] init: xellD3D12CreateContext=%d", static_cast<int>(lr));
	if (lr != XELL_RESULT_SUCCESS)
	{
		Console.Error("XeLL: xellD3D12CreateContext failed (%d), frame generation disabled.", static_cast<int>(lr));
		delete m_xefg;
		m_xefg = nullptr;
		return;
	}
	xellSetLoggingCallback(m_xefg->xell, XELL_LOGGING_LEVEL_DEBUG, XeLLLogCallback);

	// XeFG requires XeLL to be enabled. We don't call xellSleep(): PCSX2 paces frames itself.
	xell_sleep_params_t sleep = {};
	sleep.bLowLatencyMode = 1;
	lr = xellSetSleepMode(m_xefg->xell, &sleep);
	GSFrameGenLog::Write("[xefg] init: xellSetSleepMode(low latency)=%d", static_cast<int>(lr));

	xefg_swapchain_version_t ver = {};
	xefgSwapChainGetVersion(&ver);
	Console.WriteLn("D3D12: XeSS Frame Generation %u.%u.%u available.", ver.major, ver.minor, ver.patch);
	GSFrameGenLog::Write("[xefg] init: XeFG library version %u.%u.%u", ver.major, ver.minor, ver.patch);
}

bool GSDevice12::XeFGAttachSwapChain()
{
	if (!m_xefg || !m_swap_chain || m_is_exclusive_fullscreen)
		return false;
	return XeFGInit(nullptr, nullptr);
}

bool GSDevice12::XeFGCreateSwapChainFromDesc(HWND hwnd, const DXGI_SWAP_CHAIN_DESC1& desc)
{
	if (!m_xefg || m_swap_chain || m_is_exclusive_fullscreen)
		return false;

	return XeFGInit(hwnd, &desc);
}

// desc == nullptr: wrap the existing m_swap_chain (InitFromSwapChain).
// desc != nullptr: let XeFG create the native swap chain itself (InitFromSwapChainDesc).
bool GSDevice12::XeFGInit(HWND hwnd, const DXGI_SWAP_CHAIN_DESC1* desc)
{
	ClassicLocaleScope locale_scope;
	const char* const path = desc ? "from desc" : "wrap";

	// Diagnostics: the SDK sample (which works here) uses a top-level window on its main thread.
	{
		const HWND w = hwnd ? hwnd : reinterpret_cast<HWND>(m_window_info.window_handle);
		const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
		const HWND root = GetAncestor(w, GA_ROOT);
		APTTYPE apt = APTTYPE_CURRENT;
		APTTYPEQUALIFIER aptq = APTTYPEQUALIFIER_NONE;
		const HRESULT apt_hr = CoGetApartmentType(&apt, &aptq);
		DWORD wnd_pid = 0;
		const DWORD wnd_tid = GetWindowThreadProcessId(w, &wnd_pid);
		GSFrameGenLog::Write("[xefg] window: hwnd=%p style=0x%08llX child=%d root=%p top_level=%d window_thread=%lu "
							 "calling_thread=%lu com_apartment=%d (hr=0x%08X)",
			w, static_cast<unsigned long long>(style), (style & WS_CHILD) ? 1 : 0, root, (root == w) ? 1 : 0, wnd_tid,
			GetCurrentThreadId(), static_cast<int>(apt), static_cast<u32>(apt_hr));
	}

	DXGI_SWAP_CHAIN_DESC1 d = {};
	if (desc)
		d = *desc;
	else
		m_swap_chain->GetDesc1(&d);

	// Variant 0 is what we want. Variant 1 mirrors the SDK sample exactly (known to work on this
	// machine), in case one of our parameters is what XeFG rejects. Wrapping consumes the native
	// swap chain, so it only gets one try.
	const u32 num_variants = desc ? 2 : 1;
	xefg_swapchain_result_t r = XEFG_SWAPCHAIN_RESULT_ERROR_UNKNOWN;

	// Must run before the first xefgSwapChain call. 5 generated frames = up to 6x.
	if (XeFGUnlock::Apply((GSConfig.FrameGenMultiplier != 2 && !s_dynamic_two) ? 5u : 0u) == 0)
		XeFGUnlock::Observe();
	for (u32 variant = 0; variant < num_variants; variant++)
	{
		r = xefgSwapChainD3D12CreateContext(m_device.get(), &m_xefg->ctx);
		GSFrameGenLog::Write("[xefg] attach (%s, variant %u): xefgSwapChainD3D12CreateContext=%d %s", path, variant,
			static_cast<int>(r), XeFGResultName(r));
		if (r < 0)
		{
			Console.Error("XeFG: xefgSwapChainD3D12CreateContext failed (%d), not supported on this device.", static_cast<int>(r));
			m_xefg->ctx = nullptr;
			return false;
		}

		// Full SDK debug output during initialization (file only); lowered to INFO once running.
		xefgSwapChainSetLoggingCallback(m_xefg->ctx, XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG, XeFGLogCallback, nullptr);
		r = xefgSwapChainSetLatencyReduction(m_xefg->ctx, m_xefg->xell);
		GSFrameGenLog::Write("[xefg] attach: xefgSwapChainSetLatencyReduction=%d %s", static_cast<int>(r), XeFGResultName(r));

		xefg_swapchain_d3d12_init_params_t params = {};
		if (variant == 0)
		{
			params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH; // PS2: bigger Z = closer
			// Raised to the GPU maximum after GetProperties below. Initializing with
			// USE_MAX_SUPPORTED_INTERPOLATED_FRAMES left XeFG "uninitialized" on an RTX 3090.
			params.maxInterpolatedFrames = 1;
			params.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE; // the HUD is interpolated too
		}
		else
		{
			params.initFlags = 0;
			params.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
			params.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;
		}

		xefg_swapchain_properties_t props = {};
		r = xefgSwapChainD3D12GetProperties(m_xefg->ctx, &params, d.Width, d.Height, d.Format, &props);
		GSFrameGenLog::Write("[xefg] attach: GetProperties=%d %s maxSupportedInterpolations=%u descriptors=%u "
							 "buffer_heap=%llu texture_heap=%llu",
			static_cast<int>(r), XeFGResultName(r), props.maxSupportedInterpolations, props.requiredDescriptorCount,
			static_cast<unsigned long long>(props.tempBufferHeapSize),
			static_cast<unsigned long long>(props.tempTextureHeapSize));
		GSFrameGenLog::Write("[xefg] attach: %ux%u format=%u buffers=%u swap_effect=%u flags=0x%X initFlags=0x%X uiMode=%d "
							 "maxInterpolatedFrames=%u",
			d.Width, d.Height, static_cast<u32>(d.Format), d.BufferCount, static_cast<u32>(d.SwapEffect), d.Flags,
			params.initFlags, static_cast<int>(params.uiMode), params.maxInterpolatedFrames);
		m_xefg->max_supported = (r >= 0) ? props.maxSupportedInterpolations : 1;
		// Multi frame generation loads a different model, and XeFG initialized for several generated
		// frames fails (-1000) to switch down to one. So 2x initializes for one, and going between 2x
		// and 3x+ recreates the swap chain (RestartOptionsAreEqual). Needs proper testing on Intel Arc.
		if (variant == 0 && r >= 0 && props.maxSupportedInterpolations > 1 && GSConfig.FrameGenMultiplier != 2 && !s_dynamic_two)
			params.maxInterpolatedFrames = props.maxSupportedInterpolations;

		// External memory heaps, like the SDK sample. XeFG's internal allocation is what fails on
		// our device ("Invalid internal state" right after the descriptor setup).
		m_xefg->buffer_heap.reset();
		m_xefg->texture_heap.reset();
		if (props.tempBufferHeapSize && props.tempTextureHeapSize)
		{
			D3D12_HEAP_DESC hd = {};
			hd.SizeInBytes = props.tempBufferHeapSize;
			hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
			hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
			hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
			HRESULT hr = m_device->CreateHeap(&hd, IID_PPV_ARGS(m_xefg->buffer_heap.put()));
			const HRESULT hr_buf = hr;

			hd.SizeInBytes = props.tempTextureHeapSize;
			hd.Flags = D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES;
			hr = m_device->CreateHeap(&hd, IID_PPV_ARGS(m_xefg->texture_heap.put()));
			GSFrameGenLog::Write("[xefg] attach: external heaps buffer=0x%08X texture=0x%08X", static_cast<u32>(hr_buf),
				static_cast<u32>(hr));
			if (m_xefg->buffer_heap && m_xefg->texture_heap)
			{
				D3D12::SetObjectName(m_xefg->buffer_heap.get(), "XeFG buffer heap");
				D3D12::SetObjectName(m_xefg->texture_heap.get(), "XeFG texture heap");
				params.pTempBufferHeap = m_xefg->buffer_heap.get();
				params.pTempTextureHeap = m_xefg->texture_heap.get();
			}
		}

		if (desc)
		{
			r = xefgSwapChainD3D12InitFromSwapChainDesc(
				m_xefg->ctx, hwnd, desc, nullptr, m_command_queue.get(), m_dxgi_factory.get(), &params);
			GSFrameGenLog::Write("[xefg] attach (%s, variant %u): xefgSwapChainD3D12InitFromSwapChainDesc=%d %s", path,
				variant, static_cast<int>(r), XeFGResultName(r));
		}
		else
		{
			// XeFG requires the reference count to be exactly 1.
			m_swap_chain->AddRef();
			const ULONG refs = m_swap_chain->Release();
			GSFrameGenLog::Write("[xefg] attach (%s): native swap chain refcount=%lu (must be 1)", path, refs);

			// Ownership of the application swap chain moves to XeFG (it is released even on failure).
			params.pApplicationSwapChain = m_swap_chain.detach();
			r = xefgSwapChainD3D12InitFromSwapChain(m_xefg->ctx, m_command_queue.get(), &params);
			GSFrameGenLog::Write("[xefg] attach (%s, variant %u): xefgSwapChainD3D12InitFromSwapChain=%d %s", path, variant,
				static_cast<int>(r), XeFGResultName(r));
		}
		if (r >= 0)
		{
			m_xefg->max_interpolated = std::max(1u, params.maxInterpolatedFrames);
			break;
		}

		Console.Error("XeFG: swap chain initialization (%s, variant %u) failed (%d).", path, variant, static_cast<int>(r));
		xefgSwapChainDestroy(m_xefg->ctx);
		m_xefg->ctx = nullptr;
		m_xefg->buffer_heap.reset();
		m_xefg->texture_heap.reset();
	}
	if (r < 0)
		return false;

	r = xefgSwapChainD3D12GetSwapChainPtr(m_xefg->ctx, IID_PPV_ARGS(m_swap_chain.put()));
	if (r < 0 || !m_swap_chain)
	{
		Console.Error("XeFG: xefgSwapChainD3D12GetSwapChainPtr failed (%d).", static_cast<int>(r));
		GSFrameGenLog::Write("[xefg] attach (%s): GetSwapChainPtr=%d %s", path, static_cast<int>(r), XeFGResultName(r));
		m_swap_chain.reset();
		xefgSwapChainDestroy(m_xefg->ctx);
		m_xefg->ctx = nullptr;
		m_xefg->buffer_heap.reset();
		m_xefg->texture_heap.reset();
		return false;
	}

	LogSwapChainDesc("proxy swap chain", m_swap_chain.get());
	r = xefgSwapChainSetEnabled(m_xefg->ctx, 1);
	GSFrameGenLog::Write("[xefg] attach (%s): xefgSwapChainSetEnabled(1)=%d %s", path, static_cast<int>(r), XeFGResultName(r));
	xefgSwapChainSetLoggingCallback(m_xefg->ctx,
		GSConfig.UseDebugDevice ? XEFG_SWAPCHAIN_LOGGING_LEVEL_DEBUG : XEFG_SWAPCHAIN_LOGGING_LEVEL_INFO, XeFGLogCallback,
		nullptr);
	m_xefg->active = (r >= 0);
	m_xefg->tagged = false;
	m_xefg->frame_started = false;
	// The swap chain starts with the max supported generated frames and no debug features. Calling
	// xefgSwapChainSetNumInterpolatedFrames / EnableDebugFeature with the same values leaves XeFG
	// uninitialized ("Execute called before initialization"), so only call them on real changes.
	m_xefg->applied_interpolated = m_xefg->max_interpolated;
	m_xefg->applied_debug_view = 0;
	GSFrameGenStats::Stats& stats = GSFrameGenStats::Get();
	stats.xefg_available = true;
	stats.xefg_active = m_xefg->active;
	stats.max_interpolated = m_xefg->max_interpolated;
	stats.interpolated = m_xefg->active ? m_xefg->max_interpolated : 0; // initialized with the maximum
	stats.status = m_xefg->active ? "starting" : "failed to enable";
	Console.WriteLn("D3D12: XeSS Frame Generation %s.", m_xefg->active ? "enabled" : "failed to enable");
	// GPU-done feedback for the burst pacing (XeFGPacing.h, GpuFb): XeFG presents on this queue.
	if (m_xefg->active)
		XeFGPacing::GpuFb::SetQueue(m_device.get(), m_command_queue.get());
	return true;
}

void GSDevice12::XeFGDetachSwapChain()
{
	if (!m_xefg || !m_xefg->ctx)
		return;

	// All references to the proxy swap chain (and its buffers) must be gone by now.
	XeFGPacing::GpuFb::SetQueue(nullptr, nullptr);
	WaitForGPUIdle();
	const xefg_swapchain_result_t r = xefgSwapChainDestroy(m_xefg->ctx);
	GSFrameGenLog::Write("[xefg] detach: xefgSwapChainDestroy=%d %s", static_cast<int>(r), XeFGResultName(r));
	if (r < 0)
		Console.Error("XeFG: xefgSwapChainDestroy failed (%d).", static_cast<int>(r));
	m_xefg->ctx = nullptr;
	m_xefg->buffer_heap.reset();
	m_xefg->texture_heap.reset();
	m_xefg->active = false;
	GSFrameGenStats::Stats& stats = GSFrameGenStats::Get();
	stats.xefg_available = stats.xefg_active = false;
	stats.interpolated = 0;
	stats.app_fps = stats.displayed_fps = 0.0f;
	stats.status = "off";
	GSFrameGenStats::SetDisplayedFPS(0.0f);
}

void GSDevice12::XeFGBeginFrame()
{
	if (!m_xefg || !m_xefg->xell || m_xefg->frame_started)
		return;

	// PCSX2 emulates on another thread; from the GS thread's point of view the "simulation" of a
	// frame is over when it is about to be presented. Needs proper testing for latency.
	xellAddMarkerData(m_xefg->xell, m_xefg->frame_id, XELL_SIMULATION_START);
	xellAddMarkerData(m_xefg->xell, m_xefg->frame_id, XELL_SIMULATION_END);
	xellAddMarkerData(m_xefg->xell, m_xefg->frame_id, XELL_RENDERSUBMIT_START);
	m_xefg->frame_started = true;
}

void GSDevice12::XeFGBeforePresent()
{
	if (!m_xefg || !m_xefg->ctx)
		return;

	XeFGBeginFrame();

	// Apply the multiplier when it changes. Non-Intel GPUs only support one generated frame unless
	// XeFGUnlock patched the library. Needs proper testing for 3x and above.
	u32 wanted = (GSConfig.FrameGenMultiplier == 1) ?
						   (GSConfig.FrameGenDynamic ? XeFGDynamicInterpolations() : XeFGAutoInterpolations()) :
						   std::clamp<u32>(static_cast<u32>(GSConfig.FrameGenMultiplier) - 1, 1u, m_xefg->max_interpolated);
	// A fixed multiplier over the refresh rate, in fullscreen with the display in VRR mode: nothing drops the extra
	// frames there (in a window DWM does), Present blocks and the game runs slow (60 x 4 on 180 Hz: 75% speed). Use
	// the largest one that fits. Never under 3x when initialized for more, see XeFGAutoInterpolations. Needs proper
	// testing on other displays.
	if (GSConfig.FrameGenMultiplier != 1 && VrrUsable() && (m_vrr.nv_flags & 0x10) && m_vrr.game_fps > 10.0f)
	{
		const float refresh = GSFrameGenStats::Get().display_refresh_hz;
		const u32 min_interp = (m_xefg->max_interpolated > 1) ? 2u : 1u;
		while (refresh > 30.0f && wanted > min_interp && m_vrr.game_fps * static_cast<float>(wanted + 1) > refresh * 1.01f)
			wanted--;
	}
	if (m_vrr.over_until != 0)
	{
		if (Common::Timer::GetCurrentValue() < m_vrr.over_until)
			wanted = std::min(wanted, (m_xefg->max_interpolated > 1) ? 2u : 1u);
		else
			m_vrr.over_until = 0;
	}
	if (!(GSConfig.FrameGenMultiplier == 1 && GSConfig.FrameGenDynamic))
	{
		XeFGPacing::g_fractional = false;
		m_vrr.dynamic_shown = 0.0f;
		if (s_dynamic_two)
		{
			s_dynamic_two = false;
			if (GSConfig.FrameGenMultiplier != 2)
				XeFGRequestSwapChain();
		}
	}
	if (m_xefg->active && wanted != m_xefg->applied_interpolated)
	{
		const u64 set_t0 = Common::Timer::GetCurrentValue();
		const xefg_swapchain_result_t r = xefgSwapChainSetNumInterpolatedFrames(m_xefg->ctx, wanted);
		const double set_ms = Common::Timer::ConvertValueToMilliseconds(Common::Timer::GetCurrentValue() - set_t0);
		if (!XeFGPacing::g_fractional || r < 0)
			GSFrameGenLog::Write("[xefg] multiplier %s: generated frames %u (max %u) -> %d %s, %.2f ms",
			(GSConfig.FrameGenMultiplier != 1) ? "fixed" : GSConfig.FrameGenDynamic ? "dynamic" : "auto", wanted, m_xefg->max_interpolated,
			static_cast<int>(r), XeFGResultName(r), set_ms);
		m_xefg->applied_interpolated = wanted;
		GSFrameGenStats::Get().interpolated = (r >= 0) ? wanted : 0;
	}

	// SDK debug features, driven by the debug view setting.
	const auto is_sdk_view = [](u8 v) { return GSMotionVectors::IsSDKDebugView(v); };
	if (GSConfig.FrameGenDebugView != m_xefg->applied_debug_view &&
		(is_sdk_view(GSConfig.FrameGenDebugView) || is_sdk_view(m_xefg->applied_debug_view)))
	{
		using GSMotionVectors::DebugView;
		const DebugView view = static_cast<DebugView>(GSConfig.FrameGenDebugView);
		const bool only = (view == DebugView::XeFGOnlyInterpolated || view == DebugView::XeFGOnlyInterpolatedFailBlack);
		const xefg_swapchain_result_t r0 = xefgSwapChainEnableDebugFeature(
			m_xefg->ctx, XEFG_SWAPCHAIN_DEBUG_FEATURE_TAG_INTERPOLATED_FRAMES, view == DebugView::XeFGTagInterpolated, nullptr);
		const xefg_swapchain_result_t r1 =
			xefgSwapChainEnableDebugFeature(m_xefg->ctx, XEFG_SWAPCHAIN_DEBUG_FEATURE_SHOW_ONLY_INTERPOLATION, only, nullptr);
		const xefg_swapchain_result_t r2 = xefgSwapChainEnableDebugFeature(m_xefg->ctx,
			XEFG_SWAPCHAIN_DEBUG_FEATURE_PRESENT_FAILED_INTERPOLATION, view == DebugView::XeFGOnlyInterpolatedFailBlack, nullptr);
		GSFrameGenLog::Write("[xefg] debug view %u: tag=%d %s only_interpolated=%d %s failed_black=%d %s",
			static_cast<u32>(GSConfig.FrameGenDebugView), static_cast<int>(r0), XeFGResultName(r0), static_cast<int>(r1),
			XeFGResultName(r1), static_cast<int>(r2), XeFGResultName(r2));
		m_xefg->applied_debug_view = GSConfig.FrameGenDebugView;
	}

	// No inputs this frame (menus, blank frames): present without interpolating.
	if (m_xefg->active && !m_xefg->tagged)
	{
		m_xefg->stat_untagged++;
		if (m_xefg->frame_id < 30)
			GSFrameGenLog::Write("[xefg] frame %u: no inputs tagged, presenting with resetHistory", m_xefg->frame_id);
		xefg_swapchain_frame_constant_data_t constants = {};
		for (int i = 0; i < 4; i++)
		{
			constants.viewMatrix[i * 5] = 1.0f;
			constants.projectionMatrix[i * 5] = 1.0f;
		}
		constants.motionVectorScaleX = 1.0f;
		constants.motionVectorScaleY = 1.0f;
		constants.resetHistory = 1;
		xefgSwapChainTagFrameConstants(m_xefg->ctx, m_xefg->frame_id, &constants);
	}

	xellAddMarkerData(m_xefg->xell, m_xefg->frame_id, XELL_RENDERSUBMIT_END);
	xellAddMarkerData(m_xefg->xell, m_xefg->frame_id, XELL_PRESENT_START);
	xefgSwapChainSetPresentId(m_xefg->ctx, m_xefg->frame_id);
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		XeFGPacing::g_appPresentQpc.store(t.QuadPart, std::memory_order_relaxed);
	}
}

void GSDevice12::XeFGAfterPresent()
{
	if (!m_xefg || !m_xefg->ctx)
		return;

	xellAddMarkerData(m_xefg->xell, m_xefg->frame_id, XELL_PRESENT_END);

	XeFGState& st = *m_xefg;
	st.stat_presents++;
	{
		const auto t = std::chrono::steady_clock::now();
		if (st.last_present_time.time_since_epoch().count() != 0)
		{
			const double ms = std::chrono::duration<double, std::milli>(t - st.last_present_time).count();
			st.interval_sum += ms;
			st.interval_sq += ms * ms;
			st.interval_max = std::max(st.interval_max, ms);
			st.interval_min = std::min(st.interval_min, ms);
			st.interval_count++;
			st.interval_long += (st.interval_prev_mean > 0.0 && ms > st.interval_prev_mean * 1.5) ? 1 : 0;
		}
		st.last_present_time = t;
	}

	xefg_swapchain_present_status_t status = {};
	const xefg_swapchain_result_t sr = xefgSwapChainGetLastPresentStatus(m_xefg->ctx, &status);
	if (sr == XEFG_SWAPCHAIN_RESULT_SUCCESS)
	{
		static u32 s_last_error = 0;
		if (status.frameGenResult < 0 && static_cast<u32>(-status.frameGenResult) != s_last_error)
		{
			s_last_error = static_cast<u32>(-status.frameGenResult);
			Console.Warning("XeFG: last present reported %d.", static_cast<int>(status.frameGenResult));
		}
		if (static_cast<s32>(status.frameGenResult) != st.last_fg_result)
			GSFrameGenLog::Write("[xefg] frame %u: frameGenResult changed %d %s -> %d %s", st.frame_id, st.last_fg_result,
				XeFGResultName(st.last_fg_result), static_cast<int>(status.frameGenResult), XeFGResultName(status.frameGenResult));
		st.last_fg_result = static_cast<s32>(status.frameGenResult);
		st.stat_displayed += status.framesPresented;
		st.stat_fg_enabled += status.isFrameGenEnabled ? 1 : 0;
		if (st.frame_id < 30)
			GSFrameGenLog::Write("[xefg] frame %u: present status framesPresented=%u isFrameGenEnabled=%u frameGenResult=%d %s",
				st.frame_id, status.framesPresented, status.isFrameGenEnabled, static_cast<int>(status.frameGenResult),
				XeFGResultName(status.frameGenResult));
	}
	else
	{
		st.stat_status_fail++;
	}

	const auto now = std::chrono::steady_clock::now();
	const double secs = std::chrono::duration<double>(now - st.stats_start).count();
	if (secs >= 1.0)
	{
		GSFrameGenLog::Write("[xefg] 1s summary: app_presents=%.1f/s displayed=%.1f/s (ratio %.2f) fg_enabled=%u/%u tagged=%u "
							 "reset=%u untagged=%u status_unavailable=%u last_result=%d %s",
			st.stat_presents / secs, st.stat_displayed / secs,
			st.stat_presents ? static_cast<double>(st.stat_displayed) / st.stat_presents : 0.0, st.stat_fg_enabled,
			st.stat_presents, st.stat_tagged, st.stat_reset, st.stat_untagged, st.stat_status_fail, st.last_fg_result,
			XeFGResultName(st.last_fg_result));
		if (st.interval_count)
		{
			const double mean = st.interval_sum / st.interval_count;
			const double sd = std::sqrt(std::max(0.0, st.interval_sq / st.interval_count - mean * mean));
			GSFrameGenLog::Write("[pacing] app present interval mean=%.2fms sd=%.2fms min=%.2fms max=%.2fms long=%u/%u",
				mean, sd, st.interval_min, st.interval_max, st.interval_long, st.interval_count);
			st.interval_prev_mean = mean;
		}
		st.interval_sum = st.interval_sq = st.interval_max = 0.0;
		st.interval_min = 1e9;
		st.interval_count = st.interval_long = 0;

		GSFrameGenStats::Stats& stats = GSFrameGenStats::Get();
		stats.app_fps = static_cast<float>(st.stat_presents / secs);
		stats.displayed_fps = static_cast<float>(st.stat_displayed / secs);
		stats.last_result = st.last_fg_result;
		stats.last_result_name = XeFGResultName(st.last_fg_result);
		stats.xefg_active = st.active;
		stats.status = !st.active ? "disabled" :
		               (st.stat_fg_enabled == 0) ? "not generating" :
		               (st.stat_reset * 2 > st.stat_presents) ? "history resets" : "generating";
		GSFrameGenStats::SetDisplayedFPS((st.active && st.stat_fg_enabled) ? stats.displayed_fps : 0.0f);

		st.stats_start = now;
		st.stat_presents = st.stat_displayed = st.stat_tagged = st.stat_reset = 0;
		st.stat_untagged = st.stat_fg_enabled = st.stat_status_fail = 0;
	}

	m_xefg->frame_id++;
	m_xefg->tagged = false;
	m_xefg->tagged_reset = false;
	m_xefg->frame_started = false;
}

void GSDevice12::XeFGShutdown()
{
	if (!m_xefg)
		return;

	// The XeFG context must be gone (DestroySwapChain) before XeLL.
	if (m_xefg->ctx)
		XeFGDetachSwapChain();
	if (m_xefg->xell)
		xellDestroyContext(m_xefg->xell);
	delete m_xefg;
	m_xefg = nullptr;
}

bool GSDevice12::IsXeFGActive() const
{
	return m_xefg && m_xefg->active;
}

#else // ENABLE_XEFG

struct GSDevice12::XeFGState
{
};

void GSDevice12::XeFGInitialize()
{
	if (GSConfig.FrameGeneration)
		Console.Warning("D3D12: This build has no XeSS SDK, frame generation is unavailable.");
}
double GSDevice12::XeFGWaitForBurst() { return 0.0; }
u32 GSDevice12::XeFGBufferCount() { return 3; }
bool GSDevice12::XeFGAttachSwapChain() { return false; }
bool GSDevice12::XeFGCreateSwapChainFromDesc(HWND, const DXGI_SWAP_CHAIN_DESC1&) { return false; }
bool GSDevice12::XeFGInit(HWND, const DXGI_SWAP_CHAIN_DESC1*) { return false; }
void GSDevice12::XeFGDetachSwapChain() {}
void GSDevice12::XeFGBeginFrame() {}
void GSDevice12::XeFGBeforePresent() {}
void GSDevice12::XeFGAfterPresent() {}
void GSDevice12::XeFGShutdown() {}
bool GSDevice12::IsXeFGActive() const { return false; }
void GSDevice12::XeFGTagFrame(ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, const GSVector4i&, bool) {}
bool GSDevice12::XeFGPresentsWithVSync() const { return false; }
u32 GSDevice12::XeFGAutoInterpolations() { return 1; }

#endif // ENABLE_XEFG

// ---------------------------------------------------------------------------------------------
// fg-exp: display cadence / VRR detector.
// DXGI frame statistics give the time of the vblank each present reached the screen on. With a fixed
// refresh rate the times between them are whole numbers of refresh periods; with G-Sync / FreeSync the
// monitor refreshes when the frame arrives, so they are not. Works with or without XeFG, as long as the
// swap chain (or the XeFG proxy) reports statistics. Needs proper testing: windowed DWM composition,
// LFC (frame doubling below the VRR range) and monitors whose mode is not an integer rate.
// ---------------------------------------------------------------------------------------------
static float GetMonitorRefreshRate(HWND hwnd)
{
	const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW mi = {};
	mi.cbSize = sizeof(mi);
	if (!mon || !GetMonitorInfoW(mon, &mi))
		return 0.0f;
	DEVMODEW dm = {};
	dm.dmSize = sizeof(dm);
	if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) || dm.dmDisplayFrequency <= 1)
		return 0.0f;
	return static_cast<float>(dm.dmDisplayFrequency);
}

namespace
{
	bool WindowCoversMonitor(HWND hwnd)
	{
		const HWND root = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
		RECT wr;
		MONITORINFO mi = {};
		mi.cbSize = sizeof(mi);
		const HMONITOR mon = root ? MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST) : nullptr;
		if (!mon || !GetWindowRect(root, &wr) || !GetMonitorInfoW(mon, &mi))
			return false;
		return wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top && wr.right >= mi.rcMonitor.right &&
		       wr.bottom >= mi.rcMonitor.bottom && !(GetWindowLongW(root, GWL_STYLE) & WS_CAPTION);
	}
} // namespace

void GSDevice12::UpdateDisplayCadence()
{
	DisplayCadence& c = m_cadence;
	const u64 now = Common::Timer::GetCurrentValue();
	// Window <-> fullscreen: the present path changes with it, at once and not at the next once-a-second update.
	if (c.window_start != 0 && GSConfig.FrameGeneration &&
		WindowCoversMonitor(static_cast<HWND>(m_window_info.window_handle)) != m_vrr.covers_monitor)
	{
		c.refresh_hz = GetMonitorRefreshRate(static_cast<HWND>(m_window_info.window_handle));
		UpdateVrrState(c.refresh_hz);
		GSFrameGenLog::Write("[display] now %s, present path %s", m_vrr.covers_monitor ? "fullscreen" : "window", m_vrr.path ? "VRR" : "fixed");
	}
	if (c.window_start == 0)
	{
		c.window_start = now;
		c.refresh_hz = GetMonitorRefreshRate(static_cast<HWND>(m_window_info.window_handle));
	}

	DXGI_FRAME_STATISTICS fs = {};
	if (!m_swap_chain || FAILED(m_swap_chain->GetFrameStatistics(&fs)) || fs.SyncQPCTime.QuadPart == 0)
	{
		c.failures++;
	}
	else
	{
		if (c.last_present_count != 0 && fs.PresentCount > c.last_present_count && fs.SyncQPCTime.QuadPart > c.last_sync_qpc &&
			c.refresh_hz > 0.0f)
		{
			static const double qpf = []() {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return static_cast<double>(f.QuadPart);
			}();
			const double dt = static_cast<double>(fs.SyncQPCTime.QuadPart - c.last_sync_qpc) / qpf;
			const double periods = dt * c.refresh_hz;
			// Ignore hitches (over 0.25 s); everything else is a sample.
			if (dt < 0.25)
			{
				c.residual_sum += std::abs(periods - std::round(periods));
				c.samples++;
				c.presents += fs.PresentCount - c.last_present_count;
				c.seconds += dt;
			}
		}
		c.last_present_count = fs.PresentCount;
		c.last_sync_qpc = fs.SyncQPCTime.QuadPart;
	}

	const double secs = Common::Timer::ConvertValueToSeconds(now - c.window_start);
	if (secs < 1.0)
		return;

	using Display = GSFrameGenStats::Stats::Display;
	GSFrameGenStats::Stats& stats = GSFrameGenStats::Get();
	stats.display_refresh_hz = c.refresh_hz;
	if (c.samples >= 8 && c.seconds > 0.0)
	{
		// Quantized times sit near 0 (timer noise only); random ones average 0.25.
		const double residual = c.residual_sum / c.samples;
		stats.display_residual = static_cast<float>(residual);
		stats.display_fps = static_cast<float>(c.presents / c.seconds);
		stats.display = (residual < 0.08) ? Display::Fixed : (residual > 0.12) ? Display::Variable : stats.display;
	}
	else
	{
		stats.display = Display::Unknown;
		stats.display_fps = 0.0f;
	}
	UpdateVrrState(c.refresh_hz);
	if (GSConfig.FrameGeneration)
	{
		using Vrr = GSFrameGenStats::Stats::Vrr;
		GSFrameGenLog::Write("[display] monitor %.0f Hz, %.1f fps on screen, residual %.3f periods (%u samples, %u stat failures) -> %s | "
		                     "driver VRR %s (flags 0x%x), %s, present path %s",
			c.refresh_hz, stats.display_fps, stats.display_residual, c.samples, c.failures,
			(stats.display == Display::Variable) ? "VRR active" : (stats.display == Display::Fixed) ? "fixed refresh" : "unknown",
			(stats.vrr == Vrr::Active) ? "active" : (stats.vrr == Vrr::Enabled) ? "enabled" : (stats.vrr == Vrr::Off) ? "off" : "unknown",
			m_vrr.nv_flags, m_vrr.covers_monitor ? "fullscreen" : "window", m_vrr.path ? "VRR" : "fixed");
	}
	c.window_start = now;
	c.residual_sum = c.seconds = 0.0;
	c.samples = c.presents = c.failures = 0;
	// The window may have moved to another monitor; cheap enough to ask once a second.
	c.refresh_hz = GetMonitorRefreshRate(static_cast<HWND>(m_window_info.window_handle));
}

// ---------------------------------------------------------------------------------------------
// fg-exp: VRR from the driver. DXGI frame statistics can't tell VRR apart while frame generation runs: through
// XeFG's proxy swap chain they come back empty in fullscreen (1-3 samples a second) and, in a window, DWM
// composes on the fixed grid anyway. On NVIDIA the driver says it directly: NvAPI_Disp_GetVRRInfo gives
// "G-Sync enabled" and "display in VRR mode" for the monitor. nvapi64.dll is loaded at run time through
// nvapi_QueryInterface (IDs from NVIDIA's public nvapi_interface.h), nothing is linked. Other vendors keep the
// DXGI detector. Needs proper testing: other NVIDIA drivers, FreeSync on AMD/Intel, several monitors.
// ---------------------------------------------------------------------------------------------
namespace
{
	struct NvVrrInfoV1
	{
		u32 version;
		u32 flags; // bIsVRREnabled:1, bIsVRRPossible:1, bIsVRRRequested:1, bIsVRRIndicatorEnabled:1, bIsDisplayInVRRMode:1
		u32 reserved_ex[4];
	};
	using NvQueryInterfaceFn = void*(__cdecl*)(u32);
	using NvInitializeFn = int(__cdecl*)();
	using NvGetDisplayIdByNameFn = int(__cdecl*)(const char*, u32*);
	using NvGetVrrInfoFn = int(__cdecl*)(u32, NvVrrInfoV1*);

	struct NvApi
	{
		NvGetDisplayIdByNameFn display_id = nullptr;
		NvGetVrrInfoFn vrr_info = nullptr;
		bool ok = false;

		NvApi()
		{
			HMODULE dll = LoadLibraryW(L"nvapi64.dll");
			const auto qi = dll ? reinterpret_cast<NvQueryInterfaceFn>(GetProcAddress(dll, "nvapi_QueryInterface")) : nullptr;
			if (!qi)
				return;
			const auto init = reinterpret_cast<NvInitializeFn>(qi(0x0150E828u));
			display_id = reinterpret_cast<NvGetDisplayIdByNameFn>(qi(0xAE457190u));
			vrr_info = reinterpret_cast<NvGetVrrInfoFn>(qi(0xDF8FDA57u));
			ok = init && display_id && vrr_info && init() == 0;
			GSFrameGenLog::Write("[display] NVAPI %s", ok ? "loaded (VRR state from the driver)" : "not usable");
		}
	};

	// Flags for the monitor the window is on, or -1 when the driver can't say.
	s64 QueryNvVrrFlags(HWND hwnd)
	{
		static NvApi s_nv;
		if (!s_nv.ok)
			return -1;
		MONITORINFOEXA mi = {};
		mi.cbSize = sizeof(mi);
		const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
		u32 id = 0;
		if (!mon || !GetMonitorInfoA(mon, &mi) || s_nv.display_id(mi.szDevice, &id) != 0)
			return -1;
		NvVrrInfoV1 info = {};
		info.version = static_cast<u32>(sizeof(info)) | (1u << 16);
		const int r = s_nv.vrr_info(id, &info);
		static int s_last_r = 1;
		if (r != s_last_r)
		{
			s_last_r = r;
			if (r != 0)
				GSFrameGenLog::Write("[display] NvAPI_Disp_GetVRRInfo failed: %d", r);
		}
		return (r == 0) ? static_cast<s64>(info.flags) : -1;
	}
} // namespace

bool GSDevice12::VrrUsable() const
{
	// Only for a window that fills the monitor: in a window DWM still composes frame generation's presents on the
	// fixed refresh grid (measured: 5.6 / 11.1 ms on screen at 150 fps on 180 Hz) even when the driver reports the
	// display in VRR mode, so the fixed path with its vblank lock stays the better one there.
	if (!m_vrr.covers_monitor)
		return false;
	const GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
	using Vrr = GSFrameGenStats::Stats::Vrr;
	if (st.vrr == Vrr::Active || st.vrr == Vrr::Enabled)
		return true;
	// No driver answer: trust the DXGI detector.
	return st.vrr == Vrr::Unknown && st.display == GSFrameGenStats::Stats::Display::Variable;
}

// In fullscreen on a VRR display a multiplier over the refresh rate blocks Present and slows the game down. The
// once-a-second statistics take about 3 seconds to see that (a menu at 25 fps x 6 going to a race at 60 fps: 41 to
// 72% speed meanwhile), so this looks every quarter second: emulation slow and most of the time spent in Present,
// twice in a row. The multiplier then goes to the lowest one for 4 seconds, time for the normal decision to catch
// up. Needs proper testing on other displays.
void GSDevice12::UpdatePresentBlock(double present_ms)
{
	static u64 s_start = 0, s_frame = 0;
	static double s_blocked = 0.0, s_ema = 0.0;
	static u32 s_bad = 0;
	s_ema += (std::min(present_ms, 50.0) - s_ema) * 0.2;
#ifdef ENABLE_XEFG
	XeFGPacing::g_blockMs = s_ema;
	XeFGPacing::g_appPresentQpc.store(0, std::memory_order_relaxed);
#endif
	s_blocked += present_ms;
	const u64 now = Common::Timer::GetCurrentValue();
	// The game got faster (30 to 60 fps): the statistics take about two seconds, and meanwhile the VRR path presented at the top
	// of the range, where the present queue fills. Six frames in a row are enough to go to the rate they show.
	{
		static u64 s_last = 0;
		static float s_sum = 0.0f, s_max = 0.0f, s_min = 1000.0f;
		static u32 s_n = 0;
		const float dt = static_cast<float>(Common::Timer::ConvertValueToMilliseconds(now - s_last));
		s_last = now;
		if (m_vrr.path && m_vrr.game_fps > 10.0f && dt < 850.0f / m_vrr.game_fps)
		{
			s_sum += dt;
			s_max = std::max(s_max, dt);
			s_min = std::min(s_min, dt);
			if (++s_n == 6)
			{
				const float max_fps = static_cast<float>(VMManager::GetFrameRate() * std::max(0.01f, VMManager::GetTargetSpeed()));
				const float fps = std::min(6000.0f / s_sum, max_fps);
				const float refresh = GSFrameGenStats::Get().display_refresh_hz;
				if (s_max < s_min * 1.5f && refresh > 30.0f && fps * static_cast<float>(GSFrameGenStats::Get().interpolated + 1) > refresh * 0.97f)
				{
					m_vrr.game_fps = fps;
					m_vrr.fast_until = now + Common::Timer::ConvertSecondsToValue(2.0);
					UpdateVrrState(refresh);
				}
				s_n = 0, s_sum = 0.0f, s_max = 0.0f, s_min = 1000.0f;
			}
		}
		else
		{
			s_n = 0, s_sum = 0.0f, s_max = 0.0f, s_min = 1000.0f;
		}
	}
	const double ms = Common::Timer::ConvertValueToMilliseconds(now - s_start);
	if (s_start != 0 && ms < 250.0)
		return;
	const u64 frame = PerformanceMetrics::GetFrameNumber();
	const double rate = VMManager::GetFrameRate() * VMManager::GetTargetSpeed();
	const double speed = (s_start != 0 && ms < 1000.0 && frame >= s_frame && rate > 1.0) ? (frame - s_frame) * 1000.0 / (ms * rate) : 1.0;
	const bool over = GSConfig.FrameGeneration && VrrUsable() && speed < 0.9 && s_blocked > ms * 0.5;
	s_bad = over ? (s_bad + 1) : 0;
	if (s_bad >= 2 && GSFrameGenStats::Get().interpolated > 1)
	{
		if (m_vrr.over_until == 0)
			GSFrameGenLog::Write("[display] Present blocks %.0f%% of the time at %.0f%% speed: lowest multiplier", s_blocked * 100.0 / ms, speed * 100.0);
		m_vrr.over_until = now + Common::Timer::ConvertSecondsToValue(4.0);
		s_bad = 0;
	}
	s_start = now;
	s_frame = frame;
	s_blocked = 0.0;
}

// Once a second. In fullscreen with G-Sync enabled the driver runs the display in VRR mode whatever the
// present flags, so the vblank lock aims at a DWM clock the display no longer follows. On the VRR path frame
// generation presents with tearing allowed (with sync interval 0 the frame then goes out when it is ready) and
// without the vblank lock; the generated frames keep their even wall-clock steps from the real present.
// Measured with PresentMon at 50 fps x 3 on 180 Hz (ideal 6.67 ms per frame), every frame shown in all cases:
// VRR path 75.6% of frames within 0.5 ms of the ideal (sd 0.80 ms, present-to-screen 2.0 ms), fixed path in
// fullscreen 46.5% (sd 1.09 ms, 2.2 ms), window 0% (5.6 / 11.1 ms alternating, 5.6 ms). DXGI statistics
// undercount the shown frames in fullscreen (116 of 150 reported), PresentMon is the reference.
// At the top of the range (60 fps x 3 = 180 Hz) the display can't go faster and the fixed path, which measured
// perfect there, stays. Needs proper testing.
void GSDevice12::UpdateVrrState(float refresh_hz)
{
	using Vrr = GSFrameGenStats::Stats::Vrr;
	GSFrameGenStats::Stats& st = GSFrameGenStats::Get();
	const HWND hwnd = static_cast<HWND>(m_window_info.window_handle);
	const s64 flags = (GetAdapterVendorID() == 0x10DE) ? QueryNvVrrFlags(hwnd) : -1;
	m_vrr.nv_ok = flags >= 0;
	m_vrr.nv_flags = m_vrr.nv_ok ? static_cast<u32>(flags) : 0;
	st.vrr = !m_vrr.nv_ok ? Vrr::Unknown : (flags & 0x10) ? Vrr::Active : ((flags & 0x3) == 0x3) ? Vrr::Enabled : Vrr::Off;
	m_vrr.covers_monitor = WindowCoversMonitor(hwnd);
	st.fullscreen = m_vrr.covers_monitor;

	// A rate that holds for two seconds: one slow second (loading, a state) must not change the multiplier or the path.
	{
		const float fps = GetGameFPS();
		const u64 now = Common::Timer::GetCurrentValue();
		if (now < m_vrr.fast_until)
			m_vrr.last_fps = 0.0f; // set from the presents themselves, the statistics are still behind
		else
		{
			if (fps > 0.0f && std::abs(fps - m_vrr.last_fps) <= fps * 0.03f)
				m_vrr.game_fps = fps;
			m_vrr.last_fps = fps;
		}
	}

	bool path = false;
	if (XeFGPresentsWithVSync() && m_using_allow_tearing && refresh_hz > 30.0f && VrrUsable())
	{
		const float shown = (m_vrr.dynamic_shown > 0.0f) ? m_vrr.dynamic_shown : m_vrr.game_fps * static_cast<float>(st.interpolated + 1);
		path = shown > 1.0f && shown <= refresh_hz * 0.97f;
	}
	if (path != m_vrr.path)
		GSFrameGenLog::Write("[display] present path -> %s (%.1f fps x %u on %.0f Hz)", path ? "VRR" : "fixed", st.app_fps, st.interpolated + 1, refresh_hz);
	m_vrr.path = path;
	st.vrr_path = path;
#ifdef ENABLE_XEFG
	XeFGPacing::g_vrr = path;
	{
		const float shown = (m_vrr.dynamic_shown > 0.0f) ? m_vrr.dynamic_shown : m_vrr.game_fps * static_cast<float>(st.interpolated + 1);
		const bool ceiling = !path && XeFGPresentsWithVSync() && VrrUsable() && (m_vrr.nv_flags & 0x10) &&
		                     shown > refresh_hz * 0.97f && shown < refresh_hz * 1.03f;
		if (ceiling != XeFGPacing::g_ceiling)
			GSFrameGenLog::Write("[display] top of the VRR range: %s", ceiling ? "speed trim on" : "speed trim off");
		XeFGPacing::g_ceiling = ceiling;
		XeFGPacing::g_fixedFullscreen = !path && !ceiling && m_vrr.covers_monitor;
	}
#endif
}
