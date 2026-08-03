#include "isaac_sync/dispatcher.hpp"

namespace isaac_sync::v2 {

DispatchExecutionResult ExecuteDeterministicDispatch(
    std::uint32_t frame, const std::array<CustomFrameOpV1, 2>& operations,
    IHandlerInvoker& invoker, IOriginalDispatch& original,
    void* self, std::uint32_t argument) {
    DispatchExecutionResult result{};
    for (std::uint32_t slot = 0; slot < operations.size(); ++slot) {
        const auto& operation = operations[slot];
        if (IsNoOp(operation)) continue;
        const HandlerInvokeResult invoke = operation.port == 0
            ? HandlerInvokeResult::UnknownPort : invoker.Invoke(slot, operation, frame);
        if (invoke == HandlerInvokeResult::Success) {
            ++result.successful_invocations;
            continue;
        }
        result.error = invoke == HandlerInvokeResult::UnknownPort
            ? ErrorCode::FrameUnknownPort
            : invoke == HandlerInvokeResult::InvalidRef
                ? ErrorCode::DispatchRefInvalid : ErrorCode::DispatchLuaFailure;
        break;
    }
    result.original_result = original.Call(self, argument);
    return result;
}

} // namespace isaac_sync::v2
