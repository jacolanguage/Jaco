#pragma once

#include <functional>
#include <memory>
#include <unordered_set>

namespace Jaco {

struct Value;
struct Frame;
struct FunctionObject;
struct ObjectInstance;
struct ArrayObject;
struct ClassObject;

// Walks one root set and marks every reachable heap object. Heap objects are
// owned by std::shared_ptr, so collection works by clearing the outgoing
// references of unmarked objects (breaking cycles) instead of freeing memory
// directly: refcounts then drop to zero on their own.
class GcMarker {
public:
    void value(const Value& value);
    void frame(const std::shared_ptr<Frame>& frame);
    bool is_marked(const void* object) const;

private:
    bool mark_once(const void* object);
    void mark_function(const std::shared_ptr<FunctionObject>& function);
    void mark_object(const std::shared_ptr<ObjectInstance>& object);
    void mark_array(const std::shared_ptr<ArrayObject>& array);
    void mark_class(const std::shared_ptr<ClassObject>& klass);

    std::unordered_set<const void*> marked_;
};

using GcRootProvider = std::function<void(GcMarker&)>;

// Registers a heap object with the process-wide heap so cycles can be found.
// The registries hold weak references and never keep objects alive.
void gc_track(const std::shared_ptr<Frame>& object);
void gc_track(const std::shared_ptr<FunctionObject>& object);
void gc_track(const std::shared_ptr<ObjectInstance>& object);
void gc_track(const std::shared_ptr<ArrayObject>& object);
void gc_track(const std::shared_ptr<ClassObject>& object);

// A VM (or any embedder holding values) provides its root set here.
int gc_add_root_provider(GcRootProvider provider);
void gc_remove_root_provider(int id);

bool gc_should_collect();
void gc_request_collection();
void gc_collect();
long long gc_live_objects();

}
