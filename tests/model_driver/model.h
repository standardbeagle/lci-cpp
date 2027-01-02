#pragma once

// What a race model's bindings give the driver (main.cpp). One file per model implements it, and main.cpp names its
// make function in one table.

#include <memory>
#include <stdexcept>
#include <string>

namespace lci::model_driver {

/// The model asks for a fixture or an action that has no binding here.
struct Unsupported : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Any other exception out of these is a fault of the driver, never a verdict on lci.
class Model {
  public:
    virtual ~Model() = default;

    /// Forgets the scenario before and sets `fixture` up.
    virtual void reset(const std::string& fixture) = 0;

    /// Takes one step and returns once it is over.
    virtual void perform(const std::string& action,
                         const std::string& instance) = 0;

    /// The state of `instance`, read from what lci shows and never from the action asked for. What the model has no
    /// state for gets a name of its own, which fails the step.
    virtual std::string observe(const std::string& instance) = 0;
};

std::unique_ptr<Model> make_failed_build();
std::unique_ptr<Model> make_flush_during_rewatch();
std::unique_ptr<Model> make_half_written_index();

}  // namespace lci::model_driver
