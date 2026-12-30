#pragma once

#include "../arch.h"
#include <dwrite.h>
#include <mutex>

namespace zeno::shared
{
	// Process-wide shared IDWriteFactory (DWRITE_FACTORY_TYPE_SHARED).
	// Borrowed by both MonitorModule (D2DTaskbarRenderer) and LyricsModule (BitmapRenderer)
	// to avoid duplicate DirectWrite font collection / glyph cache allocations.
	// Callers that store the pointer in a ComPtr should AddRef() it; callers that
	// only borrow the raw pointer do not release it.
	inline IDWriteFactory* GetSharedDWriteFactory() noexcept
	{
		static std::once_flag initOnce;
		static IDWriteFactory* factory = nullptr;
		std::call_once(initOnce, []() noexcept {
			IDWriteFactory* created = nullptr;
			if (SUCCEEDED(DWriteCreateFactory(
					DWRITE_FACTORY_TYPE_SHARED,
					__uuidof(IDWriteFactory),
					reinterpret_cast<IUnknown**>(&created))))
			{
				factory = created;
			}
		});
		return factory;
	}
}
