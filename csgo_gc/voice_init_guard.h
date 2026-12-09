#pragma once

namespace VoiceInitGuard
{

// Install a process-wide dynamic-library load hook for the client. The hook
// fixes the CELT version range check before the engine can call the codec's Init.
// If a CELT module does not match the verified safe signature, its load is denied.
void Install();

} // namespace VoiceInitGuard
