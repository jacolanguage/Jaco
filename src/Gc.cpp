#include "jaco/Gc.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

#include "jaco/Value.hpp"

namespace Jaco {

namespace {

// The heap registry is process-wide (values can outlive a single VM through
// the C API host handles) and several VMs - one per thread - may use it at
// once, so every registry access takes this mutex. It does not make the heap
// objects themselves thread-safe: a stop-the-world scheme is the later step.
std::mutex& heap_mutex() {
    static std::mutex mutex;
    return mutex;
}

// Entries are weak: the shared_ptr owners stay in charge.
std::vector<std::weak_ptr<Frame>>& frame_registry() {
    static std::vector<std::weak_ptr<Frame>> registry;
    return registry;
}
std::vector<std::weak_ptr<FunctionObject>>& function_registry() {
    static std::vector<std::weak_ptr<FunctionObject>> registry;
    return registry;
}
std::vector<std::weak_ptr<ObjectInstance>>& object_registry() {
    static std::vector<std::weak_ptr<ObjectInstance>> registry;
    return registry;
}
std::vector<std::weak_ptr<ArrayObject>>& array_registry() {
    static std::vector<std::weak_ptr<ArrayObject>> registry;
    return registry;
}
std::vector<std::weak_ptr<ClassObject>>& class_registry() {
    static std::vector<std::weak_ptr<ClassObject>> registry;
    return registry;
}
std::map<int, GcRootProvider>& root_providers() {
    static std::map<int, GcRootProvider> providers;
    return providers;
}
int& next_root_id() {
    static int id = 1;
    return id;
}
size_t& allocations_since_collection() {
    static size_t count = 0;
    return count;
}
bool& collection_requested() {
    static bool requested = false;
    return requested;
}

const size_t collection_threshold = 4096;

template <typename T>
void track(std::vector<std::weak_ptr<T>>& registry, const std::shared_ptr<T>& object) {
    if (!object) {
        return;
    }
    std::lock_guard<std::mutex> lock(heap_mutex());
    registry.push_back(object);
    allocations_since_collection()++;
}

void clear_contents(Frame& frame) {
    frame.slots.clear();
    frame.parent.reset();
}

void clear_contents(FunctionObject& function) {
    function.captured.reset();
    function.bound_this = Value();
    function.has_bound_this = false;
}

void clear_contents(ObjectInstance& object) {
    object.fields.clear();
    object.klass.reset();
}

void clear_contents(ArrayObject& array) {
    array.items.clear();
}

void clear_contents(ClassObject& klass) {
    klass.parent.reset();
    klass.methods.clear();
    klass.default_fields.clear();
    klass.field_order.clear();
    klass.constructor.reset();
}

template <typename T>
void sweep(std::vector<std::weak_ptr<T>>& registry, const GcMarker& marker) {
    for (std::weak_ptr<T>& item : registry) {
        std::shared_ptr<T> object = item.lock();
        if (!object || marker.is_marked(object.get())) {
            continue;
        }
        clear_contents(*object);
    }
    registry.erase(
        std::remove_if(registry.begin(), registry.end(),
                       [](const std::weak_ptr<T>& item) { return item.expired(); }),
        registry.end());
}

template <typename T>
long long count_live(const std::vector<std::weak_ptr<T>>& registry) {
    long long live = 0;
    for (const std::weak_ptr<T>& item : registry) {
        if (!item.expired()) {
            live++;
        }
    }
    return live;
}

}

bool GcMarker::mark_once(const void* object) {
    return marked_.insert(object).second;
}

bool GcMarker::is_marked(const void* object) const {
    return marked_.count(object) != 0;
}

void GcMarker::frame(const std::shared_ptr<Frame>& frame_value) {
    if (!frame_value || !mark_once(frame_value.get())) {
        return;
    }
    for (const Value& slot : frame_value->slots) {
        value(slot);
    }
    if (frame_value->parent) {
        frame(frame_value->parent);
    }
}

void GcMarker::mark_function(const std::shared_ptr<FunctionObject>& function) {
    if (!function || !mark_once(function.get())) {
        return;
    }
    if (function->captured) {
        frame(function->captured);
    }
    value(function->bound_this);
}

void GcMarker::mark_object(const std::shared_ptr<ObjectInstance>& object) {
    if (!object || !mark_once(object.get())) {
        return;
    }
    mark_class(object->klass);
    for (const auto& pair : object->fields) {
        value(pair.second);
    }
}

void GcMarker::mark_array(const std::shared_ptr<ArrayObject>& array) {
    if (!array || !mark_once(array.get())) {
        return;
    }
    for (const Value& item : array->items) {
        value(item);
    }
}

void GcMarker::mark_class(const std::shared_ptr<ClassObject>& klass) {
    if (!klass || !mark_once(klass.get())) {
        return;
    }
    mark_class(klass->parent);
    for (const auto& pair : klass->methods) {
        value(pair.second);
    }
    for (const auto& pair : klass->default_fields) {
        value(pair.second);
    }
    mark_function(klass->constructor);
}

void GcMarker::value(const Value& input) {
    mark_array(input.array_data);
    mark_object(input.object_data);
    mark_class(input.class_data);
    mark_function(input.function_data);
    if (input.reference_data) {
        frame(input.reference_data->frame);
    }
    // string_data and native_data cannot contain further values
}

void gc_track(const std::shared_ptr<Frame>& object) { track(frame_registry(), object); }
void gc_track(const std::shared_ptr<FunctionObject>& object) { track(function_registry(), object); }
void gc_track(const std::shared_ptr<ObjectInstance>& object) { track(object_registry(), object); }
void gc_track(const std::shared_ptr<ArrayObject>& object) { track(array_registry(), object); }
void gc_track(const std::shared_ptr<ClassObject>& object) { track(class_registry(), object); }

int gc_add_root_provider(GcRootProvider provider) {
    std::lock_guard<std::mutex> lock(heap_mutex());
    int id = next_root_id()++;
    root_providers()[id] = std::move(provider);
    return id;
}

void gc_remove_root_provider(int id) {
    std::lock_guard<std::mutex> lock(heap_mutex());
    root_providers().erase(id);
}

bool gc_should_collect() {
    std::lock_guard<std::mutex> lock(heap_mutex());
    if (root_providers().size() > 1) {
        // another VM (thread) is alive and its stack could move while it is
        // marked: automatic collection waits for the single-VM case until a
        // stop-the-world scheme exists
        return false;
    }
    return collection_requested() || allocations_since_collection() >= collection_threshold;
}

void gc_request_collection() {
    std::lock_guard<std::mutex> lock(heap_mutex());
    collection_requested() = true;
}

void gc_collect() {
    std::lock_guard<std::mutex> lock(heap_mutex());
    GcMarker marker;
    for (const auto& pair : root_providers()) {
        pair.second(marker);
    }
    sweep(frame_registry(), marker);
    sweep(function_registry(), marker);
    sweep(object_registry(), marker);
    sweep(array_registry(), marker);
    sweep(class_registry(), marker);
    allocations_since_collection() = 0;
    collection_requested() = false;
}

long long gc_live_objects() {
    std::lock_guard<std::mutex> lock(heap_mutex());
    return count_live(frame_registry()) + count_live(function_registry()) +
           count_live(object_registry()) + count_live(array_registry()) +
           count_live(class_registry());
}

}
