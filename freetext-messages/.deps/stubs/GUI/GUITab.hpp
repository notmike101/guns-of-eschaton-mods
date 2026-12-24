#pragma once
// Layout-neutral stub for the UE4SS GUI header chain (Console/LiveView/Mods pull
// submodules this build cannot fetch). A C++ mod never populates GUITabs, so the
// element type only needs to exist for the shared_ptr/vector template arguments;
// the object layout handed to UE4SS comes from the real CppUserModBase.hpp and
// String/StringType.hpp, not from this stub.
#include <functional>
#include <memory>

namespace RC {
namespace GUI {
class GUITab
{
public:
    using RenderFunctionType = std::function<void()>;
};
} // namespace GUI
} // namespace RC