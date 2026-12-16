#include "WindowsWindow.h"
#include "Renderer/GraphicsContext.h"
#include "Application.h" 
#include "Events/ApplicationEvent.h"
#include "UI/Widget.h"
#include "Events/MouseEvent.h"
#include "Events/KeyEvent.h"
#include "Core/GameKeyboardInput.h"
#include <iostream>
#include <shellapi.h>
#include <windows.h>
#include <windowsx.h>
#include <utility>
#include <vector>
#include <stdexcept>
//#include "imgui.h"

//extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace CCEngine
{ 
	namespace
	{
		bool s_ControlKeyDown = false;
		bool s_ShiftKeyDown = false;

		bool IsWindowInputEnabled(WindowsWindow* window)
		{
			return !Application::Get() || !window || Application::Get()->IsInputEnabledForWindow(window);
		}

		void ActivateWindowInput(WindowsWindow* window)
		{
			if (Application::Get() && window)
				Application::Get()->ActivateInputWindow(window);
		}

		bool IsFramePoint(HWND hWnd, LPARAM lParam)
		{
			POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
			ScreenToClient(hWnd, &pt);

			RECT rc;
			GetClientRect(hWnd, &rc);

			const int borderWidth = 8;
			const int titleHeight = 24;
			return pt.x < borderWidth ||
				pt.x >= rc.right - borderWidth ||
				pt.y < borderWidth ||
				pt.y >= rc.bottom - borderWidth ||
				(pt.y >= 0 && pt.y <= titleHeight);
		}
	}

	LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
	{
		WindowsWindow* window = reinterpret_cast<WindowsWindow*>(GetWindowLongPtr(hWnd, GWLP_USERDATA));

        // 겹친 패널을 클릭해도 이전 Game View의 좌표 안일 수 있다. 클릭 수신 위젯이
        // 포커스를 다시 얻도록 비워 두면 게임 입력이 Inspector/메뉴에 함께 전달되지 않는다.
        if ((message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN
            || message == WM_NCLBUTTONDOWN || message == WM_NCRBUTTONDOWN)
            && GameKeyboardInput::AcceptsInput())
            UI::Widget::ClearKeyboardFocus();
        if (message == WM_NCDESTROY)
            GameKeyboardInput::OnFocusLost(hWnd);

		switch (message)
		{
		case WM_GETMINMAXINFO:
		{
			if (!window)
				break;
			auto* limits = reinterpret_cast<MINMAXINFO*>(lParam);
			if (window->GetMinimumWidth() > 0)
				limits->ptMinTrackSize.x = static_cast<LONG>(window->GetMinimumWidth());
			if (window->GetMinimumHeight() > 0)
				limits->ptMinTrackSize.y = static_cast<LONG>(window->GetMinimumHeight());
			return 0;
		}
		case WM_SETFOCUS:
		{
			ActivateWindowInput(window);
			break;
		}
		case WM_NCLBUTTONDOWN:
		case WM_NCRBUTTONDOWN:
		{
			ActivateWindowInput(window);
			return DefWindowProc(hWnd, message, wParam, lParam);
		}
		case WM_KILLFOCUS:
			if (GameKeyboardInput::OnFocusLost(hWnd))
				UI::Widget::ClearKeyboardFocus();
			s_ControlKeyDown = false;
			s_ShiftKeyDown = false;
			break;
		case WM_SYSKEYDOWN:
			GameKeyboardInput::OnKey(hWnd, (int)wParam, true, (lParam & (1LL << 30)) != 0);
			break;
		case WM_SYSKEYUP:
			GameKeyboardInput::OnKey(hWnd, (int)wParam, false, false);
			break;
		case WM_KEYDOWN:
		{
			if (wParam == VK_CONTROL || wParam == VK_LCONTROL || wParam == VK_RCONTROL)
				s_ControlKeyDown = true;
			if (wParam == VK_SHIFT || wParam == VK_LSHIFT || wParam == VK_RSHIFT)
				s_ShiftKeyDown = true;
			if (!IsWindowInputEnabled(window))
				return 0;

			if (GameKeyboardInput::OnKey(hWnd, (int)wParam, true, (lParam & (1LL << 30)) != 0))
				return 0;

			if (window && window->GetRootUI())
			{
				// 비동기 키 상태 조회는 자동 입력과 빠른 chord에서 이미 풀린 값을 돌려줄 수 있다.
				// WM_KEYDOWN/UP 순서로 유지한 modifier를 이벤트에 실어 수신 시점의 조합을 보존한다.
				const bool repeat = (lParam & (1LL << 30)) != 0;
				CCEngine::KeyPressedEvent e((int)wParam, s_ControlKeyDown, s_ShiftKeyDown, repeat);
				// 키는 현재 포커스 위젯에 먼저 전달한다. 처리되지 않은 키만 UI 트리를 순회해
				// 전역 단축키나 포커스가 필요 없는 패널이 받을 수 있게 한다.
				if (!CCEngine::UI::Widget::DispatchKeyToKeyboardFocus(window->GetRootUI(), e))
					window->GetRootUI()->OnEvent(e);
			}
			return 0;
		}
		case WM_KEYUP:
		{
			GameKeyboardInput::OnKey(hWnd, (int)wParam, false, false);
			if (wParam == VK_CONTROL || wParam == VK_LCONTROL || wParam == VK_RCONTROL)
				s_ControlKeyDown = false;
			if (wParam == VK_SHIFT || wParam == VK_LSHIFT || wParam == VK_RSHIFT)
				s_ShiftKeyDown = false;
			return 0;
		}
		case WM_CHAR:
		{
			if (!IsWindowInputEnabled(window))
				return 0;

			if (window && window->GetRootUI() && wParam >= 32 && wParam <= 126)
			{
				CCEngine::TextInputEvent e((char)wParam);
				window->GetRootUI()->OnEvent(e);
			}
			return 0;
		}
		case WM_SIZE:
		{
			if (wParam == SIZE_MINIMIZED) return 0;

			UINT width = LOWORD(lParam);
			UINT height = HIWORD(lParam);

			if (window)
			{
				window->SetWidth(width);
				window->SetHeight(height);

				if (window->GetContext())
				{
					window->GetContext()->ResizeBuffers(width, height);
				}

				if (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window))
				{
					CCEngine::WindowResizeEvent e(width, height);
					CCEngine::Application::Get()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_CLOSE:
		{
			if (CCEngine::Application::Get() &&
				CCEngine::Application::Get()->IsMainWindow(window))
			{
				CCEngine::WindowCloseEvent e;
				CCEngine::Application::Get()->OnEvent(e);
			}
			else
			{
				if (window)
				{
					window->SetShouldClose(true);
				}
				//DestroyWindow(hWnd);
			}
			return 0;
		}
		break;

		case WM_DESTROY:
		{
			if (CCEngine::Application::Get() &&
				CCEngine::Application::Get()->IsMainWindow(window))
			{
				PostQuitMessage(0);
			}
			return 0;
		}
		break;

		case WM_NCCREATE:
		{
			LPCREATESTRUCT cs = reinterpret_cast<LPCREATESTRUCT>(lParam);
			SetWindowLongPtr(hWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
			return DefWindowProc(hWnd, message, wParam, lParam);
		}
		break;

		case WM_LBUTTONUP:
		{
			ReleaseCapture();
			if (!IsWindowInputEnabled(window))
				return 0;

			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				CCEngine::MouseButtonReleasedEvent e(0, mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_RBUTTONUP:
		{
			ReleaseCapture();
			if (!IsWindowInputEnabled(window))
				return 0;

			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				CCEngine::MouseButtonReleasedEvent e(1, mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_MBUTTONUP:
		{
			ReleaseCapture();
			if (!IsWindowInputEnabled(window))
				return 0;

			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				// 중클릭은 그래프 패닝처럼 버튼 종류가 의미를 갖는 도구에서 사용한다.
				// 좌/우클릭과 같은 이벤트 경로로 보내야 패널별 캡처와 차단 규칙도 같이 적용된다.
				CCEngine::MouseButtonReleasedEvent e(2, mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		//
		case WM_LBUTTONDOWN:
		{
			ActivateWindowInput(window);
			if (!IsWindowInputEnabled(window) && !IsFramePoint(hWnd, lParam))
				return 0;

			SetCapture(hWnd);
			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				CCEngine::MouseButtonPressedEvent e(0, mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_RBUTTONDOWN:
		{
			ActivateWindowInput(window);
			if (!IsWindowInputEnabled(window) && !IsFramePoint(hWnd, lParam))
				return 0;

			SetCapture(hWnd);
			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				CCEngine::MouseButtonPressedEvent e(1, mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_MBUTTONDOWN:
		{
			ActivateWindowInput(window);
			if (!IsWindowInputEnabled(window) && !IsFramePoint(hWnd, lParam))
				return 0;

			SetCapture(hWnd);
			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				// Windows 메시지의 중클릭을 엔진의 button 2 규칙으로 맞춘다.
				// 이 변환이 없으면 Animator Graph의 휠 클릭 패닝은 시작 이벤트를 받을 수 없다.
				CCEngine::MouseButtonPressedEvent e(2, mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_MOUSEMOVE:
		{
			if (!IsWindowInputEnabled(window))
				return 0;

			if (window)
			{
				float mouseX = static_cast<float>((short)LOWORD(lParam));
				float mouseY = static_cast<float>((short)HIWORD(lParam));

				CCEngine::MouseMovedEvent e(mouseX, mouseY);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;


		case WM_NCHITTEST:  
		{
			LRESULT hit = DefWindowProc(hWnd, message, wParam, lParam);

			// 마우스가 창 안에 있을 때
			if (hit == HTCLIENT)
			{
				POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
				ScreenToClient(hWnd, &pt);

				RECT rc;
				GetClientRect(hWnd, &rc);

				// ==========================================================
				// ★ 1. 메인 창 8방향 리사이즈 테두리 수동 판정! (두께 8px)
				// WM_NCCALCSIZE로 OS 테두리를 날렸기 때문에 여기서 부활시켜야 합니다.
				// ==========================================================
				int borderWidth = 8;
				bool isLeft = pt.x < borderWidth;
				bool isRight = pt.x >= rc.right - borderWidth;
				bool isTop = pt.y < borderWidth;
				bool isBottom = pt.y >= rc.bottom - borderWidth;

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));
				if (isMainWindow && window->GetWindowMode() != WindowMode::Windowed)
					return HTCLIENT;
				bool isDockRootWindow = !isMainWindow && window->GetRootUI() && window->GetRootUI()->GetName() == "DockRoot";
				if (isDockRootWindow)
				{
					if (isBottom && isLeft) return HTBOTTOMLEFT;
					if (isBottom && isRight) return HTBOTTOMRIGHT;
					if (isLeft) return HTLEFT;
					if (isRight) return HTRIGHT;
					if (isBottom) return HTBOTTOM;
					if (pt.y >= 0 && pt.y <= 24 && pt.x < (rc.right - 30))
					{
						return HTCAPTION;
					}
					if (isTop) return HTTOP;
				}

				if (isTop && isLeft) return HTTOPLEFT;
				if (isTop && isRight) return HTTOPRIGHT;
				if (isBottom && isLeft) return HTBOTTOMLEFT;
				if (isBottom && isRight) return HTBOTTOMRIGHT;
				if (isLeft) return HTLEFT;
				if (isRight) return HTRIGHT;
				if (isBottom) return HTBOTTOM;
				if (isTop) return HTTOP;

				// ==========================================================
				// ★ 2. 테두리가 아니라면 커스텀 타이틀 바 판정 (드래그용)
				// ==========================================================
				if (isMainWindow)
				{
					// 상단 24px 영역 (우측 100px의 닫기 버튼 영역 제외)
					if (pt.y >= 0 && pt.y <= 24 && pt.x < (rc.right - 100))
					{
						return HTCAPTION;
					}
				}
			}
			return hit;
		}
		break;

		case WM_MOUSEWHEEL:
		{
			if (!IsWindowInputEnabled(window))
				return 0;

			if (window)
			{
				// GET_WHEEL_DELTA_WPARAM은 휠 회전 방향과 크기를 반환합니다. (보통 120 단위)
				// 120으로 나누면 한 틱당 1.0 또는 -1.0이 됩니다.
				float yOffset = (float)GET_WHEEL_DELTA_WPARAM(wParam) / (float)WHEEL_DELTA;

				// X축 휠(틸트)은 지금 사용하지 않으므로 0.0f로 줍니다.
				CCEngine::MouseScrolledEvent e(0.0f, yOffset);

				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
				{
					CCEngine::Application::Get()->OnEvent(e);
				}

				if (!e.Handled && window->GetRootUI())
				{
					window->GetRootUI()->OnEvent(e);
				}
			}
			return 0;
		}
		break;

		case WM_DROPFILES:
		{
			ActivateWindowInput(window);
			if (!window || !IsWindowInputEnabled(window))
			{
				DragFinish(reinterpret_cast<HDROP>(wParam));
				return 0;
			}

			HDROP dropHandle = reinterpret_cast<HDROP>(wParam);
			POINT dropPoint = { 0, 0 };
			DragQueryPoint(dropHandle, &dropPoint);

			std::vector<std::filesystem::path> droppedPaths;
			UINT fileCount = DragQueryFileW(dropHandle, 0xFFFFFFFF, nullptr, 0);
			droppedPaths.reserve(fileCount);

			for (UINT i = 0; i < fileCount; ++i)
			{
				UINT length = DragQueryFileW(dropHandle, i, nullptr, 0);
				if (length == 0)
					continue;

				std::wstring pathText(length + 1, L'\0');
				DragQueryFileW(dropHandle, i, pathText.data(), length + 1);
				pathText.resize(length);
				droppedPaths.emplace_back(pathText);
			}

			DragFinish(dropHandle);

			if (!droppedPaths.empty())
			{
				CCEngine::FileDropEvent e(std::move(droppedPaths), (float)dropPoint.x, (float)dropPoint.y);
				bool isMainWindow = (CCEngine::Application::Get() &&
					CCEngine::Application::Get()->IsMainWindow(window));

				if (isMainWindow)
					CCEngine::Application::Get()->OnEvent(e);

				if (!e.Handled && window->GetRootUI())
					window->GetRootUI()->OnEvent(e);
			}

			return 0;
		}
		break;

		case WM_NCCALCSIZE:
		{
			// wParam이 TRUE일 때 0을 반환하면, OS가 기본적으로 그리는 창 테두리 영역을 무시하고
			// 창의 전체 크기를 클라이언트 영역(도화지)으로 확장합니다.
			// 이를 통해 상단에 남은 하얀색 선(잔여 테두리)이 완벽하게 제거됩니다.
			if (wParam == TRUE)
			{
				return 0;
			}
		}
		break;



		}
		return DefWindowProc(hWnd, message, wParam, lParam);
	}



	WindowsWindow::WindowsWindow(const WindowProps& props)
	{
		Init(props);
	}

	WindowsWindow::~WindowsWindow()
	{
		Shutdown();
	}

	std::pair<float, float> WindowsWindow::GetMousePosition() const
	{
		POINT pt;
		GetCursorPos(&pt);               // 모니터 전역 좌표 획득
		ScreenToClient(m_Window, &pt);   // 현재 윈도우(HWND) 기준 로컬 좌표로 변환
		return { (float)pt.x, (float)pt.y };
	}

	bool WindowsWindow::IsMouseButtonPressed(int button) const
	{
		int vKey = 0;
		if (button == 0) vKey = VK_LBUTTON;
		else if (button == 1) vKey = VK_RBUTTON;
		else if (button == 2) vKey = VK_MBUTTON;

		return (GetAsyncKeyState(vKey) & 0x8000) != 0;
	}

	void WindowsWindow::SetPosition(int x, int y)
	{
		SetWindowPos(m_Window, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	}

	void WindowsWindow::SetMinimumSize(unsigned int width, unsigned int height)
	{
		m_MinimumWidth = width;
		m_MinimumHeight = height;
	}

	std::pair<int, int> WindowsWindow::GetScreenMousePosition() const
	{
		POINT pt;
		GetCursorPos(&pt);
		return { (int)pt.x, (int)pt.y };
	}

	void WindowsWindow::SetShouldClose(bool shouldClose)
	{
		m_ShouldClose = shouldClose;
	}

	void WindowsWindow::Init(const WindowProps& props)
	{
		m_Data.Title = props.Title;
		m_Data.Width = props.Width;
		m_Data.Height = props.Height;
		m_Data.Mode = props.Mode;

		WNDCLASSEX wc = { 0 };
		wc.cbSize = sizeof(WNDCLASSEX);
		wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
		wc.lpfnWndProc = WndProc;
		wc.hInstance = GetModuleHandle(nullptr);
		wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
		wc.lpszClassName = L"CCEngineWindowClass";

		RegisterClassEx(&wc);

		std::wstring titleWide(m_Data.Title.begin(), m_Data.Title.end());

		DWORD windowStyle = props.Mode == WindowMode::Windowed
			? WS_POPUP | WS_THICKFRAME
			: WS_POPUP;

		MONITORINFO monitorInfo = {};
		monitorInfo.cbSize = sizeof(MONITORINFO);
		GetMonitorInfo(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &monitorInfo);
		const RECT placementArea = props.Mode == WindowMode::Fullscreen
			? monitorInfo.rcMonitor
			: monitorInfo.rcWork;

		int windowX = placementArea.left + ((placementArea.right - placementArea.left) - static_cast<int>(m_Data.Width)) / 2;
		int windowY = placementArea.top + ((placementArea.bottom - placementArea.top) - static_cast<int>(m_Data.Height)) / 2;
		if (props.Mode == WindowMode::Fullscreen)
		{
			windowX = monitorInfo.rcMonitor.left;
			windowY = monitorInfo.rcMonitor.top;
			m_Data.Width = static_cast<unsigned int>(monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left);
			m_Data.Height = static_cast<unsigned int>(monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top);
		}

		m_Window = CreateWindowEx(
			0, wc.lpszClassName, titleWide.c_str(),
			windowStyle,
			windowX, windowY, m_Data.Width, m_Data.Height,
			nullptr, nullptr, wc.hInstance, this
		);
		if (!m_Window)
			throw std::runtime_error("CreateWindowEx failed: " + std::to_string(GetLastError()));
		GraphicsContext* previousContext = GraphicsContext::GetCurrent();
		try
		{
			m_Context = GraphicsContext::Create(m_Window, props.SharedGraphicsDevice);
			if (!m_Context)
				throw std::runtime_error("Graphics context factory returned null.");
			m_Context->Init();
			// 창을 생성하는 도중 기존 패널의 그리기 대상까지 바뀌면 안 된다.
			if (previousContext)
				previousContext->MakeCurrent();
		}
		catch (...)
		{
			// 생성자 실패 시 소멸자가 호출되지 않으므로 HWND와 부분 생성 Context를 여기서 회수한다.
			Shutdown();
			if (previousContext)
				previousContext->MakeCurrent();
			throw;
		}
		DragAcceptFiles(m_Window, TRUE);
		ShowWindow(m_Window, SW_SHOW);
	}

	bool WindowsWindow::IsWindowMinimized() const
	{
		return m_Window && IsIconic(m_Window) != FALSE;
	}

	void WindowsWindow::Shutdown()
	{
		if (m_Context)
		{
			delete m_Context;
			m_Context = nullptr;
		}

		if (m_Window)
		{
			DragAcceptFiles(m_Window, FALSE);
			DestroyWindow(m_Window);
			m_Window = nullptr;
		}
	}

	void WindowsWindow::OnUpdate()
	{
		// 메시지 펌프: 윈도우 이벤트를 가져와서 처리함
		MSG msg;
		while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT) // WM_QUIT 메시지가 오면 창을 닫아야 함
			{
				m_ShouldClose = true;
			}

			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}

	}

}
