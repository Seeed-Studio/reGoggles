import { createHashRouter, Navigate, RouterProvider } from "react-router-dom";
import { CameraParamsPage } from "./pages/CameraParamsPage";
import { CaptureTypesPage } from "./pages/CaptureTypesPage";
import { DeviceInfoPage } from "./pages/DeviceInfoPage";
import { DeviceWifiPage } from "./pages/DeviceWifiPage";
import { FilesPage } from "./pages/FilesPage";
import { ForwardPage } from "./pages/ForwardPage";
import { LogsPage } from "./pages/LogsPage";
import { IoPage, ModulesPage, TofPage } from "./pages/ModulesPage";
import { PreviewPage } from "./pages/PreviewPage";
import { SettingsPage } from "./pages/SettingsPage";
import { StatusPage } from "./pages/StatusPage";
import { TerminalPage } from "./pages/TerminalPage";
import { UpgradePage } from "./pages/UpgradePage";
import { AppShell } from "./shell/AppShell";

const router = createHashRouter([
  {
    path: "/",
    element: <AppShell />,
    children: [
      { index: true, element: <StatusPage /> },
      { path: "preview", element: <PreviewPage /> },
      { path: "files", element: <FilesPage /> },
      { path: "device/info", element: <DeviceInfoPage /> },
      { path: "device/wifi", element: <DeviceWifiPage /> },
      { path: "device/capture", element: <CaptureTypesPage /> },
      { path: "device/camera", element: <CameraParamsPage /> },
      { path: "device/modules", element: <ModulesPage /> },
      { path: "device/modules/tof", element: <TofPage /> },
      { path: "device/modules/io", element: <IoPage /> },
      { path: "settings", element: <SettingsPage /> },
      { path: "upgrade", element: <UpgradePage /> },
      { path: "terminal", element: <TerminalPage /> },
      { path: "logs", element: <Navigate to="/device/logs" replace /> },
      { path: "device/logs", element: <LogsPage /> },
      { path: "forward", element: <ForwardPage /> },
    ],
  },
]);

export function App() {
  return <RouterProvider router={router} />;
}
