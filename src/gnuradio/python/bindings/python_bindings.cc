/*
 * Python bindings for GNU Radio 3.10+.
 */

#include <pybind11/pybind11.h>

#include <gnuradio/sync_block.h>
#include <gnuradio/iqtaxi/rx_source.h>
#include <gnuradio/iqtaxi/tx_sink.h>
#include <gnuradio/iqtaxi/u230_blocks.h>

namespace py = pybind11;

PYBIND11_MODULE(iqtaxi_python, m)
{
    py::module_::import("gnuradio.gr");

    m.doc() = "IQTAXI GNU Radio blocks";

    py::class_<
        gr::iqtaxi::rx_source,
        gr::sync_block,
        gr::iqtaxi::rx_source::sptr>(m, "rx_source")
        .def(py::init(&gr::iqtaxi::rx_source::make),
             py::arg("device") = "E100",
             py::arg("addr") = "192.168.1.10",
             py::arg("sample_rate") = 1000000.0,
             py::arg("center_freq") = 100000000.0,
             py::arg("gain") = 10.0,
             py::arg("samples_per_work") = 4096,
             py::arg("channels") = 1,
             py::arg("gain_ch1") = 10.0)
        .def("set_sample_rate", &gr::iqtaxi::rx_source::set_sample_rate)
        .def("set_center_freq", &gr::iqtaxi::rx_source::set_center_freq)
        .def("set_gain", &gr::iqtaxi::rx_source::set_gain)
        .def("set_gain_ch1", &gr::iqtaxi::rx_source::set_gain_ch1);

    py::class_<
        gr::iqtaxi::tx_sink,
        gr::sync_block,
        gr::iqtaxi::tx_sink::sptr>(m, "tx_sink")
        .def(py::init(&gr::iqtaxi::tx_sink::make),
             py::arg("device") = "E100",
             py::arg("addr") = "192.168.1.10",
             py::arg("sample_rate") = 1000000.0,
             py::arg("center_freq") = 100000000.0,
             py::arg("attenuation") = 0.0,
             py::arg("samples_per_packet") = 1024,
             py::arg("timed") = false,
             py::arg("start_delay_ms") = 0.0,
             py::arg("channels") = 1,
             py::arg("attenuation_ch1") = 0.0)
        .def("set_sample_rate", &gr::iqtaxi::tx_sink::set_sample_rate)
        .def("set_center_freq", &gr::iqtaxi::tx_sink::set_center_freq)
        .def("set_attenuation", &gr::iqtaxi::tx_sink::set_attenuation)
        .def("set_attenuation_ch1", &gr::iqtaxi::tx_sink::set_attenuation_ch1);
    using gr::iqtaxi::u230_rx_source;
    using gr::iqtaxi::u230_tx_sink;
    py::class_<u230_rx_source, gr::sync_block, u230_rx_source::sptr>(m, "u230_rx_source")
        .def(py::init(&u230_rx_source::make))
        .def("configure_idle", &u230_rx_source::configure_idle)
        .def("configure_tuning", &u230_rx_source::configure_tuning)
        .def("retain_rf_for_retune", &u230_rx_source::retain_rf_for_retune)
        .def("set_gain", &u230_rx_source::set_gain)
        .def("set_gain_ch1", &u230_rx_source::set_gain_ch1)
        .def("received_samples", &u230_rx_source::received_samples)
        .def("rx_gaps", &u230_rx_source::rx_gaps)
        .def("applied_center_freq", &u230_rx_source::applied_center_freq)
        .def("applied_sample_rate", &u230_rx_source::applied_sample_rate)
        .def("failed", &u230_rx_source::failed);
    py::class_<u230_tx_sink, gr::sync_block, u230_tx_sink::sptr>(m, "u230_tx_sink")
        .def(py::init(&u230_tx_sink::make))
        .def("configure_idle", &u230_tx_sink::configure_idle)
        .def("accepted_samples", &u230_tx_sink::accepted_samples)
        .def("played_samples", &u230_tx_sink::played_samples)
        .def("set_attenuation", &u230_tx_sink::set_attenuation)
        .def("set_attenuation_ch1", &u230_tx_sink::set_attenuation_ch1)
        .def("rf_enabled", &u230_tx_sink::rf_enabled)
        .def("applied_center_freq", &u230_tx_sink::applied_center_freq)
        .def("failed", &u230_tx_sink::failed);
}
