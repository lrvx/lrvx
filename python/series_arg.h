#pragma once

// A one-dimensional series argument for the batch functions.
//
// py::array_t<T, c_style | forcecast> takes anything numpy can turn into an
// array and the bindings read buf.shape[0] and size() from it. A number
// became an array with no dimension, so shape[0] read past the shape and
// lrvx.sma(5.0, 3) crashed the process; a table with two columns was read
// row by row as one long series. Series<T, "name"> is the same array with a
// check: anything that is not one-dimensional raises ValueError, and the
// message names the argument and the shape it got. A binding that takes its
// series as a Series gets the check without code of its own.
//
// The Python signature, and so the stubs, are those of the plain array.

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>

#include <cstddef>
#include <string>

namespace lrvx_py
{

// The argument's name as a template argument, so the caster can put it in
// the message: Series<double, "close">.
template <std::size_t N>
struct ArgName
{
  char text[N]{};
  constexpr ArgName(const char (&s)[N])
  {
    for (std::size_t i = 0; i < N; ++i)
    {
      text[i] = s[i];
    }
  }
};

template <typename T>
using ContiguousArray = pybind11::array_t<T, pybind11::array::c_style | pybind11::array::forcecast>;

// Holds the array rather than deriving from it: a py::object subclass would
// match pybind11's own caster for objects as well, and the two would be
// ambiguous. It reads like the array it holds and converts to it.
template <typename T, ArgName Name>
class Series
{
 public:
  Series() = default;
  explicit Series(ContiguousArray<T> a) : _array(std::move(a)) {}

  operator const ContiguousArray<T>&() const { return _array; }
  const ContiguousArray<T>& array() const { return _array; }
  pybind11::buffer_info request() const { return _array.request(); }
  const T* data() const { return _array.data(); }
  pybind11::ssize_t size() const { return _array.size(); }
  pybind11::ssize_t ndim() const { return _array.ndim(); }
  pybind11::ssize_t shape(pybind11::ssize_t dim) const { return _array.shape(dim); }
  const pybind11::ssize_t* shape() const { return _array.shape(); }

 private:
  ContiguousArray<T> _array;
};

inline std::string shapeText(const pybind11::array& a)
{
  // As numpy prints a shape: (), (3,), (3, 2).
  std::string out = "(";
  for (pybind11::ssize_t i = 0; i < a.ndim(); ++i)
  {
    out += (i > 0 ? ", " : "") + std::to_string(a.shape(i));
  }
  return out + (a.ndim() == 1 ? ",)" : ")");
}

}  // namespace lrvx_py

namespace pybind11::detail
{

template <typename T, lrvx_py::ArgName Name>
struct type_caster<lrvx_py::Series<T, Name>>
{
  using Array = lrvx_py::ContiguousArray<T>;
  using Inner = type_caster<Array>;
  using SeriesType = lrvx_py::Series<T, Name>;

 public:
  PYBIND11_TYPE_CASTER(SeriesType, Inner::name);

  bool load(handle src, bool convert)
  {
    Inner inner;
    if (!inner.load(src, convert))
    {
      return false;
    }
    Array a = cast_op<Array&&>(std::move(inner));
    if (a.ndim() != 1)
    {
      throw value_error(std::string(Name.text) +
                        " must be a one-dimensional array or list, got shape " +
                        lrvx_py::shapeText(a));
    }
    value = SeriesType(std::move(a));
    return true;
  }

  static handle cast(const SeriesType& src, return_value_policy policy, handle parent)
  {
    return Inner::cast(src.array(), policy, parent);
  }
};

}  // namespace pybind11::detail
