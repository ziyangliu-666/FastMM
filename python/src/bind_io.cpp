// fastmm.InputWriter and fastmm.OutputReader: the two ends of a stream's ring outside the engine
// (core/input_ring.hpp), with the fields of the stream's schema as keyword arguments and dicts.
#include "bind_common.hpp"

#include "fastmm/core/fixed_point.hpp"
#include "fastmm/core/input.hpp"
#include "fastmm/core/input_ring.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>

namespace fastmm::py_bind {

namespace {

InputSchema schema_of(const std::string& text) {
  Result<InputSchema, std::string> s = parse_input_schema(text);
  if (!s) throw py::value_error(s.error());
  return std::move(*s);
}

// One field of `rec` from a Python number.
void put(const InputField& f, const py::handle& v, std::byte* rec) {
  std::byte* at = rec + f.offset;
  const auto store = [&](auto x) { std::memcpy(at, &x, sizeof x); };
  switch (f.type) {
    case InputFieldType::kPx:
    case InputFieldType::kQty:
    case InputFieldType::kRatio:
    case InputFieldType::kNotional: {
      const double d = v.cast<double>();
      if (!std::isfinite(d) || std::fabs(d) > kMaxFixed)
        throw py::value_error("field '" + f.name + "': " + std::to_string(d) +
                              " is not a fixed-point value");
      store(static_cast<std::int64_t>(std::llround(d * static_cast<double>(kFixedScale))));
      return;
    }
    case InputFieldType::kI64:
    case InputFieldType::kDur:
      store(v.cast<std::int64_t>());
      return;
    case InputFieldType::kU64:
      store(v.cast<std::uint64_t>());
      return;
    case InputFieldType::kF64:
      store(v.cast<double>());
      return;
    case InputFieldType::kI32:
      store(v.cast<std::int32_t>());
      return;
    case InputFieldType::kU32:
      store(v.cast<std::uint32_t>());
      return;
    case InputFieldType::kBool:
      store(static_cast<std::uint8_t>(v.cast<bool>() ? 1 : 0));
      return;
  }
}

py::object get(const InputField& f, const std::byte* rec) {
  const std::byte* at = rec + f.offset;
  const auto load = [&](auto x) {
    std::memcpy(&x, at, sizeof x);
    return x;
  };
  switch (f.type) {
    case InputFieldType::kPx:
    case InputFieldType::kQty:
    case InputFieldType::kRatio:
    case InputFieldType::kNotional:
      return py::float_(static_cast<double>(load(std::int64_t{})) /
                        static_cast<double>(kFixedScale));
    case InputFieldType::kI64:
    case InputFieldType::kDur:
      return py::int_(load(std::int64_t{}));
    case InputFieldType::kU64:
      return py::int_(load(std::uint64_t{}));
    case InputFieldType::kF64:
      return py::float_(load(double{}));
    case InputFieldType::kI32:
      return py::int_(load(std::int32_t{}));
    case InputFieldType::kU32:
      return py::int_(load(std::uint32_t{}));
    case InputFieldType::kBool:
      return py::bool_(load(std::uint8_t{}) != 0);
  }
  return py::none();
}

struct PyInputWriter {
  InputSchema schema;
  std::optional<InputWriter> w;

  // write(key, *, sent_ns=None, **fields)
  bool write(const std::string& key, const py::kwargs& fields) {
    std::array<std::byte, kMaxInputBytes> rec{};
    std::int64_t sent = -1;
    for (const auto& [k, v] : fields) {
      const std::string name = py::str(k);
      if (name == "sent_ns") {
        if (!v.is_none()) sent = v.cast<std::int64_t>();
        continue;
      }
      const InputField* f = schema.find(name);
      if (f == nullptr) throw py::type_error("the schema has no field '" + name + "'");
      put(*f, v, rec.data());
    }
    if (key.size() > kInputKeyLen)
      throw py::value_error("key '" + key + "' is longer than " + std::to_string(kInputKeyLen));
    py::gil_scoped_release release;
    return w->write(key, std::span<const std::byte>(rec.data(), schema.size), sent);
  }
};

struct PyOutputReader {
  InputSchema schema;
  std::optional<OutputReader> r;

  py::object read() {
    const InputWire* rec = r->read();
    if (rec == nullptr) return py::none();
    py::dict d;
    std::array<std::byte, kMaxInputBytes> data{};
    std::memcpy(data.data(), rec->data, rec->size);
    for (const InputField& f : schema.fields) {
      if (f.offset + size_of(f.type) <= rec->size) d[py::str(f.name)] = get(f, data.data());
    }
    return py::make_tuple(std::string(rec->key_view()), rec->seq, rec->sent_ns, d);
  }
};

}  // namespace

void bind_io(py::module_& m) {
  m.def("input_ring_path",
        &input_ring_path,
        py::arg("engine"),
        py::arg("stream"),
        "The ring a session named `engine` makes for its [[inputs]] stream: "
        "/dev/shm/fastmm-<engine>.in.<stream>.");
  m.def("output_ring_path",
        &output_ring_path,
        py::arg("engine"),
        py::arg("stream"),
        "The ring a session makes for its [[outputs]] stream: "
        "/dev/shm/fastmm-<engine>.out.<stream>.");

  py::class_<PyInputWriter>(
      m,
      "InputWriter",
      "The producer of an [[inputs]] stream: writes records into the ring a running session made. "
      "One writer per ring; a session that restarts makes the ring again and the writer follows "
      "within a second.")
      .def(py::init([](const std::string& path, const std::string& schema) {
             PyInputWriter p;
             p.schema = schema_of(schema);
             auto w = InputWriter::open(path);
             if (!w) throw py::value_error(w.error());
             p.w.emplace(std::move(*w));
             return p;
           }),
           py::arg("path"),
           py::arg("schema"))
      .def_static(
          "create",
          [](const std::string& path, const std::string& schema, std::size_t ring_bytes) {
            PyInputWriter p;
            p.schema = schema_of(schema);
            if (ring_bytes < 4096 || (ring_bytes & (ring_bytes - 1)) != 0)
              throw py::value_error("ring_bytes: a power of two from 4096");
            auto w = InputWriter::create(path, ring_bytes);
            if (!w) throw py::value_error(w.error());
            p.w.emplace(std::move(*w));
            return p;
          },
          py::arg("path"),
          py::arg("schema"),
          py::arg("ring_bytes") = std::size_t{1} << 20,
          "A writer that makes its own ring at `path`, for a session reading it with source = "
          "\"shm:<path>\". A ring already there is replaced unless another writer holds it.")
      .def("write",
           &PyInputWriter::write,
           py::arg("key"),
           "write(key, *, sent_ns=None, **fields). One record for `key` (\"venue:symbol\"; \"\" "
           "for a stream without keys), its fields "
           "as keyword arguments (floats for px, qty, ratio and notional; a missing field is 0). "
           "sent_ns is the record's timestamp (UTC ns; default now). False when the ring is full: "
           "the record is dropped.")
      .def_property_readonly("path", [](const PyInputWriter& p) { return p.w->path(); })
      .def_property_readonly("written", [](const PyInputWriter& p) { return p.w->written(); })
      .def_property_readonly("dropped", [](const PyInputWriter& p) { return p.w->dropped(); });

  py::class_<PyOutputReader>(
      m,
      "OutputReader",
      "The reader of an [[outputs]] stream's ring: read() returns (key, seq, sent_ns, fields) or "
      "None.")
      .def(py::init([](const std::string& path, const std::string& schema) {
             PyOutputReader p;
             p.schema = schema_of(schema);
             auto r = OutputReader::open(path);
             if (!r) throw py::value_error(r.error());
             p.r.emplace(std::move(*r));
             return p;
           }),
           py::arg("path"),
           py::arg("schema"))
      .def("read", &PyOutputReader::read)
      .def_property_readonly("gaps", [](const PyOutputReader& p) { return p.r->gaps(); });
}

}  // namespace fastmm::py_bind
