#pragma once

#include <functional>

using CancelPredicate = std::function<bool()>;

[[nodiscard]] inline bool isCancelRequested(const CancelPredicate& predicate) noexcept
{
  if (!predicate)
  {
    return false;
  }
  try
  {
    return predicate();
  }
  catch (...)
  {
    return true;
  }
}
