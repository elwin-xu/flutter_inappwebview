#include "texture_bridge.h"

#include <windows.foundation.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <iostream>

#include "util/direct3d11.interop.h"

#if !defined(____x_ABI_CWindows_CGraphics_CCapture_CIGraphicsCaptureSession5_INTERFACE_DEFINED__)
namespace ABI {
  namespace Windows {
    namespace Graphics {
      namespace Capture {
        MIDL_INTERFACE("67c0ea62-1f85-5061-925a-239be0ac09cb")
        IGraphicsCaptureSession5 : public IInspectable
        {
        public:
          virtual HRESULT STDMETHODCALLTYPE get_MinUpdateInterval(
            ABI::Windows::Foundation::TimeSpan* value) = 0;
          virtual HRESULT STDMETHODCALLTYPE put_MinUpdateInterval(
            ABI::Windows::Foundation::TimeSpan value) = 0;
        };
      }
    }
  }
}
#endif

namespace flutter_inappwebview_plugin
{
  const int kNumBuffers = 3;

  // 1 ms in 100-nanosecond TimeSpan ticks; lifts Windows 11 24H2+'s default 16 ms WGC throttle
  // which otherwise skips alternate ticks on >60 Hz / mixed-refresh DWM clocks (e.g. 72 Hz -> 36 FPS).
  constexpr INT64 kMinUpdateIntervalTicks = 10000;

  TextureBridge::TextureBridge(GraphicsContext* graphics_context,
    ABI::Windows::UI::Composition::IVisual* visual)
    : graphics_context_(graphics_context)
  {
    capture_item_ =
      graphics_context_->CreateGraphicsCaptureItemFromVisual(visual);
    assert(capture_item_);

    capture_item_->add_Closed(
      Microsoft::WRL::Callback<ABI::Windows::Foundation::ITypedEventHandler<
      ABI::Windows::Graphics::Capture::GraphicsCaptureItem*,
      IInspectable*>>(
        [](ABI::Windows::Graphics::Capture::IGraphicsCaptureItem* item,
          IInspectable* args) -> HRESULT
        {
          std::cerr << "Capture item was closed." << std::endl;
          return S_OK;
        })
      .Get(),
          &on_closed_token_);
  }

  TextureBridge::~TextureBridge()
  {
    {
      // Drain any in-flight free-threaded FrameArrived callback before tearing down members.
      const std::lock_guard<std::mutex> gate_lock(callback_gate_->mutex);
      callback_gate_->alive = false;
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    StopInternal();
    if (capture_item_) {
      capture_item_->remove_Closed(on_closed_token_);
    }
  }

  bool TextureBridge::Start()
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (is_running_ || !capture_item_) {
      return false;
    }

    ABI::Windows::Graphics::SizeInt32 size;
    capture_item_->get_Size(&size);

    frame_pool_ = graphics_context_->CreateFreeThreadedCaptureFramePool(
      graphics_context_->device(),
      static_cast<ABI::Windows::Graphics::DirectX::DirectXPixelFormat>(
        kPixelFormat),
      kNumBuffers, size);
    if (!frame_pool_) {
      frame_pool_ = graphics_context_->CreateCaptureFramePool(
        graphics_context_->device(),
        static_cast<ABI::Windows::Graphics::DirectX::DirectXPixelFormat>(
          kPixelFormat),
        kNumBuffers, size);
    }
    assert(frame_pool_);
    if (!frame_pool_) {
      return false;
    }

    using FrameArrivedHandler = Microsoft::WRL::Implements<
      Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
      ABI::Windows::Foundation::ITypedEventHandler<
        ABI::Windows::Graphics::Capture::Direct3D11CaptureFramePool*,
        IInspectable*>,
      Microsoft::WRL::FtmBase>;

    auto gate = callback_gate_;
    frame_pool_->add_FrameArrived(
      Microsoft::WRL::Callback<FrameArrivedHandler>(
        [this, gate](ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool*
          pool,
          IInspectable* args) -> HRESULT
        {
          const std::lock_guard<std::mutex> gate_lock(gate->mutex);
          if (!gate->alive) {
            return S_OK;
          }
          OnFrameArrived();
          return S_OK;
        })
      .Get(),
          &on_frame_arrived_token_);

    if (FAILED(frame_pool_->CreateCaptureSession(capture_item_.get(),
      capture_session_.put()))) {
      std::cerr << "Creating capture session failed." << std::endl;
      return false;
    }

    if (auto session5 = capture_session_.try_as<
          ABI::Windows::Graphics::Capture::IGraphicsCaptureSession5>()) {
      ABI::Windows::Foundation::TimeSpan interval = { kMinUpdateIntervalTicks };
      session5->put_MinUpdateInterval(interval);
    }

    if (SUCCEEDED(capture_session_->StartCapture())) {
      is_running_ = true;
      return true;
    }

    return false;
  }

  void TextureBridge::Stop()
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    StopInternal();
  }

  void TextureBridge::StopInternal()
  {
    if (is_running_) {
      is_running_ = false;
      if (frame_pool_) {
        frame_pool_->remove_FrameArrived(on_frame_arrived_token_);
      }
      if (capture_session_) {
        if (auto closable =
          capture_session_.try_as<ABI::Windows::Foundation::IClosable>()) {
          closable->Close();
        }
        capture_session_ = nullptr;
      }
      if (frame_pool_) {
        if (auto closable =
          frame_pool_.try_as<ABI::Windows::Foundation::IClosable>()) {
          closable->Close();
        }
        frame_pool_ = nullptr;
      }
    }
  }

  void TextureBridge::OnFrameArrived()
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (!is_running_) {
      return;
    }

    bool has_frame = false;

    winrt::com_ptr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame>
      frame;
    auto hr = frame_pool_->TryGetNextFrame(frame.put());
    if (SUCCEEDED(hr) && frame) {
      winrt::com_ptr<
        ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface>
        frame_surface;

      if (SUCCEEDED(frame->get_Surface(frame_surface.put()))) {
        auto texture =
          TryGetDXGIInterfaceFromObject<ID3D11Texture2D>(frame_surface);
        has_frame = !ShouldDropFrame();
        if (has_frame && texture) {
          OnCapturedFrame(std::move(texture));
        }
      }
      if (auto closable = frame.try_as<ABI::Windows::Foundation::IClosable>()) {
        closable->Close();
      }
    }

    if (needs_update_) {
      ABI::Windows::Graphics::SizeInt32 size;
      capture_item_->get_Size(&size);
      frame_pool_->Recreate(
        graphics_context_->device(),
        static_cast<ABI::Windows::Graphics::DirectX::DirectXPixelFormat>(
          kPixelFormat),
        kNumBuffers, size);
      needs_update_ = false;
    }

    if (has_frame && frame_available_) {
      frame_available_();
    }
  }

  bool TextureBridge::ShouldDropFrame()
  {
    if (!frame_duration_.has_value()) {
      return false;
    }
    auto now = std::chrono::high_resolution_clock::now();

    bool should_drop_frame = false;
    if (last_frame_timestamp_.has_value()) {
      auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last_frame_timestamp_.value());
      should_drop_frame = diff < frame_duration_.value();
    }

    if (!should_drop_frame) {
      last_frame_timestamp_ = now;
    }
    return should_drop_frame;
  }

  void TextureBridge::NotifySurfaceSizeChanged()
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    needs_update_ = true;
  }

  void TextureBridge::SetFpsLimit(std::optional<int> max_fps)
  {
    const std::lock_guard<std::mutex> lock(mutex_);
    auto value = max_fps.value_or(0);
    if (value != 0) {
      frame_duration_ = FrameDuration(1000.0 / value);
    }
    else {
      frame_duration_.reset();
      last_frame_timestamp_.reset();
    }
  }
}