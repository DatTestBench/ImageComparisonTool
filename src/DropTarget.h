#pragma once

#include <Windows.h>
#include <oleidl.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

// Accepts files dragged onto the window, from Explorer or any app that offers them as a file list or a path. Positions
// are in client pixels.
class DropTarget final : public IDropTarget
{
public:

	struct Callbacks
	{
		std::function<void(POINT)> over;    // While files are dragged over the window.
		std::function<void()> leave;        // The drag left the window, or ended in a drop.
		std::function<void(std::vector<std::string>, POINT)> drop;
	};

	DropTarget(HWND window, Callbacks callbacks);

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
	ULONG STDMETHODCALLTYPE AddRef() override;
	ULONG STDMETHODCALLTYPE Release() override;

	HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override;
	HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL point, DWORD* effect) override;
	HRESULT STDMETHODCALLTYPE DragLeave() override;
	HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override;

private:

	static std::vector<std::string> ReadFiles(IDataObject* data);
	POINT ToClient(POINTL point) const;

	HWND m_Window;
	Callbacks m_Callbacks;
	std::atomic<ULONG> m_References = 1;
	bool m_Accepting = false;
};
