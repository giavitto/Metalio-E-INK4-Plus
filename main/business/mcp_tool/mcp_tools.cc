#include "mcp_tools.h"

// Remote MCP control tools (upgrade_firmware, camera, reboot, device status) disabled.
void InitializeDeviceMcpTools(Board&, const McpToolActions&, std::function<void(const std::string&)>) {}
