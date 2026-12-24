#include "bindings.h"

namespace nb = nanobind;

namespace {
PyObject* engineError = nullptr;
} // namespace

NB_MODULE(_engine, m) {
    m.doc() = "Chora's simulator";
    engineError = PyErr_NewException("chora._engine.EngineError", PyExc_ValueError, nullptr);
    m.attr("EngineError") = nb::handle(engineError);
    nb::register_exception_translator([](const std::exception_ptr& p, void*) {
        try {
            std::rethrow_exception(p);
        } catch (const chora::Error& e) { // args: (code, detail)
            const nb::tuple args = nb::make_tuple(e.code(), e.detail());
            PyErr_SetObject(engineError, args.ptr());
        }
    });
    m.def("version", &chora::engineVersion);
    bindTables(m);
    bindGraphs(m);
    bindFields(m);
    bindDynamics(m);
    bindPictures(m);
}
