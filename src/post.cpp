//! \file post.cpp

#include "opensd/post.h"
#include "opensd/circuit.h"
#include "opensd/file_utils.h"
#include "opensd/settings.h"
#include "opensd/message_passing.h"

#include <deque>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace opensd {

namespace py = pybind11;

std::ofstream f1;
std::vector<std::unique_ptr<Calculate>> Calculate::registry;
const std::vector<std::string> node_items = {"tpres_gues", "spres_gues", "ttemp_gues", "tenth_gues", "rhomass", "msource", "esource"};
const std::vector<std::string> pipe_node_items = {"tpres_gues", "spres_gues", "ttemp_gues", "tenth_gues", "rhomass"};
const std::vector<std::string> pipe_items = {"vflow", "velocity", "mflow"};
const std::vector<std::string> face_items = {"vflow", "velocity", "mflow"};
bool output_has_header = false;

// Map to access Node attributes by string
std::unordered_map<std::string, std::function<double(const Node&)>> nodeAttributeMap = {
  {"tpres_gues", &Node::tpres_gues},
  {"spres_gues", &Node::spres_gues},
  {"ttemp_gues", &Node::ttemp_gues},
  {"tenth_gues", &Node::tenth_gues},
  {"msource", &Node::msource},
  {"esource", &Node::esource},
  // {"volume", &Node::volume},
  // {"velocity", &Node::velocity},
  // Add other mappings as needed
};

std::unordered_map<std::string, std::function<double(const Face&)>> faceAttributeMap = {
  {"vflow", &Face::vflow_gues},
  {"velocity", &Face::velocity},
  {"mflow", &Face::mflow}
};

double nodeAttributeValue(const Node& node, const std::string& item)
{
  if (item == "rhomass") return node.ther_gues ? node.ther_gues->rhomass() : 0.0;

  auto it = nodeAttributeMap.find(item);
  return it != nodeAttributeMap.end() ? it->second(node) : 0.0;
}

std::string faceIdentifier(const Face& face)
{
  if (const auto* pface = dynamic_cast<const PFace*>(&face)) {
    return pface->pipe ? pface->pipe->identifier + "_face" + std::to_string(face.faceno) : "face" + std::to_string(face.faceno);
  }
  return "face" + std::to_string(face.faceno);
}

void writeCell(const std::string& value)
{
  f1 << "," << value;
}

void appendHeaderCell(std::ostringstream& out, const std::string& value)
{
  out << "," << value;
}

void writeCell(double value)
{
  f1 << "," << std::setprecision(7) << value;
}

std::string buildHeader()
{
  std::ostringstream out;
  out << " time(s)";

  for (const auto& circuit : model::circuits) {
    for (const auto& ger : circuit->gers) {
      appendHeaderCell(out, "vflow_gues:" + ger->identifier);
    }
    for (const auto& item : pipe_items) {
      for (const auto& pipe : circuit->pipes) {
        appendHeaderCell(out, item + ":" + pipe->identifier);
      }
    }
    for (const auto& item : face_items) {
      for (const auto& face : circuit->faces) {
        appendHeaderCell(out, item + ":" + faceIdentifier(*face));
      }
    }
    for (const auto& item : pipe_node_items) {
      for (const auto& pipe : circuit->pipes) {
        appendHeaderCell(out, item + ":" + pipe->identifier + "_upstream");
        appendHeaderCell(out, item + ":" + pipe->identifier + "_downstream");
      }
    }
    for (const auto& item : node_items) {
      for (const auto& node : circuit->nodes) {
        appendHeaderCell(out, item + ":" + node->identifier);
      }
    }
  }
  for (const auto& calc : Calculate::registry) {
    appendHeaderCell(out, calc->identifier());
  }

  return out.str();
}

std::vector<std::string> readLastNonEmptyRows(const std::string& path, std::size_t row_count)
{
  std::ifstream fin(path);
  std::deque<std::string> rows;
  std::string line;

  while (std::getline(fin, line)) {
    if (line.empty()) continue;
    rows.push_back(line);
    if (rows.size() > row_count) rows.pop_front();
  }

  return {rows.begin(), rows.end()};
}

void openFile(const std::string& outputFile) {
  (void)outputFile;
  std::string fixedOutputFile = "output.res";
  std::string bPath = (std::filesystem::current_path() / fixedOutputFile).string();

  std::vector<std::string> retained_rows;
  if (settings::run_mode == RunMode::TRANSIENT) {
    retained_rows = readLastNonEmptyRows(bPath, 2);
  }

  f1.open(bPath, std::ios::out | std::ios::trunc);
  output_has_header = false;

  const std::string expected_header = buildHeader();
  if (retained_rows.size() == 2 && retained_rows.front() == expected_header) {
    for (const auto& row : retained_rows) {
      f1 << row << '\n';
    }
    output_has_header = true;
  }
}


Calculate::Calculate(pugi::xml_node node)
{
  identifier_ = node.attribute("identifier").as_string();
  function_name_ = node.attribute("function").as_string();

  for (auto comp : node.children("component")) {
    component_ids_.push_back(comp.attribute("id").as_string());
  }

  py::gil_scoped_acquire gil;
  py::module sys = py::module::import("sys");
  sys.attr("path").attr("insert")(0, ".");
  py::module scripts = py::module::import("scripts");
  callable_ = scripts.attr(function_name_.c_str());
  if (!PyCallable_Check(callable_.ptr())) {
    throw std::runtime_error("Post calculation function '" + function_name_ + "' is not callable");
  }
}

void Calculate::update(double time, double delt)
{
  py::gil_scoped_acquire gil;
  py::module scripts = py::module::import("scripts");
  scripts.attr("time") = time;
  scripts.attr("delt") = delt;

  py::object result;
  if (component_ids_.empty()) {
    result = callable_();
  } else {
    py::module bindings = py::module::import("bindings");
    py::tuple args(component_ids_.size());
    for (size_t i = 0; i < component_ids_.size(); ++i) {
      args[i] = bindings.attr("get_comp")(component_ids_[i]);
    }
    result = callable_(*args);
  }

  if (!result.is_none()) {
    val = result.cast<double>();
    timeSeries.push_back(val);
  }
}

void writeOutput(double time, double delt) {
  if (mpi::rank == 0 && !output_has_header) {
    writeHeader();
  }
  writeValue(time, delt);
}

void writeHeader() {
  f1 << buildHeader() << '\n';
  output_has_header = true;
}

void writeValue(double time, double delt) {
  // Match buildHeader's model order. Only owners contribute, so the sum
  // excludes ghost copies without changing any solver state on rank zero.
  std::vector<double> row;
  for (const auto& circuit : model::circuits) {
    std::unordered_set<const Face*> faces;
    std::unordered_set<const Node*> nodes;
    for (const auto& face : circuit->faces_owned) faces.insert(face.get());
    for (const auto& node : circuit->nodes_owned) nodes.insert(node.get());
    auto nodeValue = [&](const auto& node, const std::string& item) {
      return nodes.count(node.get()) ? nodeAttributeValue(*node, item) : 0.0;
    };
    for (const auto& ger : circuit->gers) {
      row.push_back(faces.count(ger.get()) ? ger->vflow_gues * ger->ther_gues->rhomass() : 0.0);
    }
    for (const auto& item : pipe_items) {
      const auto& value = faceAttributeMap.at(item);
      for (const auto& pipe : circuit->pipes) {
        // Each rank contributes its share of the whole-pipe mean.
        double sum = 0.0;
        for (const auto& face : pipe->faces) {
          if (faces.count(face.get())) sum += value(*face);
        }
        row.push_back(pipe->faces.empty() ? 0.0 : sum / pipe->faces.size());
      }
    }
    for (const auto& item : face_items) {
      const auto& value = faceAttributeMap.at(item);
      for (const auto& face : circuit->faces) {
        row.push_back(faces.count(face.get()) ? value(*face) : 0.0);
      }
    }
    for (const auto& item : pipe_node_items) {
      for (const auto& pipe : circuit->pipes) {
        row.push_back(nodeValue(pipe->unode, item));
        row.push_back(nodeValue(pipe->dnode, item));
      }
    }
    for (const auto& item : node_items) {
      for (const auto& node : circuit->nodes) row.push_back(nodeValue(node, item));
    }
  }

  if (mpi::n_procs > 1) {
    MPI_Reduce(mpi::rank == 0 ? MPI_IN_PLACE : row.data(), row.data(),
               static_cast<int>(row.size()), MPI_DOUBLE, MPI_SUM, 0, mpi::intracomm);
    if (mpi::rank != 0) return;
  }
  f1 << std::setw(10) << std::setprecision(4) << time;
  for (double value : row) writeCell(value);
  for (const auto& calc : Calculate::registry) {
    writeCell(calc->val);
  }
  f1 << '\n';
  f1.flush();
}

namespace {

// Feedback callbacks run on every rank and can read nodes and pipes outside
// the local partition. Only the owner contributes each value in model order.
void sync_feedback_inputs()
{
  size_t count = 0;
  for (const auto& circuit : model::circuits)
    count += circuit->nodes.size() + circuit->faces.size();

  std::vector<double> values(count, 0.0);
  size_t offset = 0;
  for (const auto& circuit : model::circuits) {
    for (const auto& node : circuit->nodes_owned)
      values[offset + node->node_ind] = node->stemp_gues;
    offset += circuit->nodes.size();
    for (auto i : circuit->face_indices_owned)
      values[offset + i] = circuit->faces[i]->mflow;
    offset += circuit->faces.size();
  }

  MPI_Allreduce(MPI_IN_PLACE, values.data(), static_cast<int>(count),
                MPI_DOUBLE, MPI_SUM, mpi::intracomm);

  offset = 0;
  for (const auto& circuit : model::circuits) {
    for (const auto& node : circuit->nodes)
      node->stemp_gues = values[offset++];
    for (const auto& face : circuit->faces)
      face->mflow = values[offset++];

    // Match the serial mean even when a pipe spans several ranks.
    for (const auto& pipe : circuit->pipes) {
      if (pipe->faces.empty()) continue;
      double sum = 0.0;
      for (const auto& face : pipe->faces) sum += face->mflow;
      pipe->mflow = sum / pipe->faces.size();
    }
  }
}

} // namespace

void updateCalcs(double time, double delt) {
  if (Calculate::registry.empty()) return;
  if (mpi::n_procs > 1) sync_feedback_inputs();
  for (auto& calc : Calculate::registry) {
    calc->update(time, delt);
  }
}

void read_post_xml()
{
  std::string filename = settings::path_input + "post.xml";
  if (!file_exists(filename)) {
    return;
  }

  pugi::xml_document doc;
  if (!doc.load_file(filename.c_str())) {
    throw std::runtime_error("Error: cannot open post.xml");
  }

  read_post_xml(doc.child("post"));
}

void read_post_xml(pugi::xml_node root)
{
  Calculate::registry.clear();
  for (auto calc_node : root.children("calculate")) {
    Calculate::registry.push_back(std::make_unique<Calculate>(calc_node));
  }
}

} // namespace opensd
