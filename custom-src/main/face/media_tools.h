#pragma once
// media_tools.h — голосовые команды радио и музыки с SD через MCP.
// Регистрируется при старте платы (до AddCommonTools), чтобы тула попали
// в инвентарь MCP-сервера.

namespace media_tools {
void Register();
}  // namespace media_tools
