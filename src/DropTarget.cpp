#include "DropTarget.h"

#include <shellapi.h>

#include <filesystem>

#include "Clipboard.h"
#include "Core/PathUtf8.h"

DropTarget::DropTarget(HWND window, Callbacks callbacks)
	: m_Window(window)
	  , m_Callbacks(std::move(callbacks))
{
}

HRESULT DropTarget::QueryInterface(REFIID riid, void** object)
{
	if (riid == IID_IUnknown || riid == IID_IDropTarget)
	{
		*object = static_cast<IDropTarget*>(this);
		AddRef();
		return S_OK;
	}
	*object = nullptr;
	return E_NOINTERFACE;
}

ULONG DropTarget::AddRef()
{
	return ++m_References;
}

ULONG DropTarget::Release()
{
	const ULONG references = --m_References;
	if (references == 0)
		delete this;
	return references;
}

std::vector<std::string> DropTarget::ReadFiles(IDataObject* data)
{
	FORMATETC format = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	STGMEDIUM medium = { };
	std::vector<std::string> files;
	if (SUCCEEDED(data->GetData(&format, &medium)))
	{
		if (const auto drop = static_cast<HDROP>(GlobalLock(medium.hGlobal)))
		{
			files = FilesFromHDROP(drop);
			GlobalUnlock(medium.hGlobal);
		}
		ReleaseStgMedium(&medium);
		return files;
	}
	// Some apps drag a path as text.
	format.cfFormat = CF_UNICODETEXT;
	if (SUCCEEDED(data->GetData(&format, &medium)))
	{
		if (const auto* text = static_cast<const wchar_t*>(GlobalLock(medium.hGlobal)))
		{
			std::wstring path = text;
			GlobalUnlock(medium.hGlobal);
			std::erase(path, L'"');
			std::error_code ec;
			if (std::filesystem::is_regular_file(path, ec))
				files.push_back(PathToUtf8(path));
		}
		ReleaseStgMedium(&medium);
	}
	return files;
}

POINT DropTarget::ToClient(POINTL point) const
{
	POINT client = { point.x, point.y };
	ScreenToClient(m_Window, &client);
	return client;
}

HRESULT DropTarget::DragEnter(IDataObject* data, DWORD, POINTL point, DWORD* effect)
{
	FORMATETC files = { CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	FORMATETC text = { CF_UNICODETEXT, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	m_Accepting = data->QueryGetData(&files) == S_OK || data->QueryGetData(&text) == S_OK;
	*effect = m_Accepting ? DROPEFFECT_COPY : DROPEFFECT_NONE;
	if (m_Accepting && m_Callbacks.over)
		m_Callbacks.over(ToClient(point));
	return S_OK;
}

HRESULT DropTarget::DragOver(DWORD, POINTL point, DWORD* effect)
{
	*effect = m_Accepting ? DROPEFFECT_COPY : DROPEFFECT_NONE;
	if (m_Accepting && m_Callbacks.over)
		m_Callbacks.over(ToClient(point));
	return S_OK;
}

HRESULT DropTarget::DragLeave()
{
	m_Accepting = false;
	if (m_Callbacks.leave)
		m_Callbacks.leave();
	return S_OK;
}

HRESULT DropTarget::Drop(IDataObject* data, DWORD, POINTL point, DWORD* effect)
{
	*effect = DROPEFFECT_NONE;
	if (m_Callbacks.leave)
		m_Callbacks.leave();
	if (!m_Accepting)
		return S_OK;
	m_Accepting = false;
	std::vector<std::string> files = ReadFiles(data);
	if (files.empty())
		return S_OK;
	*effect = DROPEFFECT_COPY;
	if (m_Callbacks.drop)
		m_Callbacks.drop(std::move(files), ToClient(point));
	return S_OK;
}
