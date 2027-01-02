#pragma once

namespace gta4 {

// Called by the thread that presents a frame (the guest's render thread).
// Thread pinning cannot find it by name: guest threads are XThreadXXXXXXXX.
void NoteFrameThread();

}  // namespace gta4
