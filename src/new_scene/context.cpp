#include "context.hpp"

#include "basic.hpp"
#include "utils/log.hpp"

#include <vector>

using namespace std;

namespace {
// ------ global variables -----

vector<Node>     nodes{};
vector<uint16_t> free_handles{};
vector<uint16_t> roots{};

// ------ functions ------

// handle


bool is_valid_handle(Handle h) {
	if(h.id_ >= nodes.size()) {
		return false;
	}
	if(ranges::contains(free_handles, h.id_)) {
		return false;
	}

	return true;
}

Handle create_handle() {
	Handle h{};

	if(!free_handles.empty()) {
		h.id_ = free_handles.back();
		if(nodes[h.id_].gen_ != k_none - 1) {
			h.gen_ = ++nodes[h.id_].gen_;
			free_handles.pop_back();
			return h;
		}
	}
	const size_t id = nodes.size();

	if(id >= numeric_limits<uint16_t>::max()) {
		Log::fatal("Too many objects, please contact the developer!");
	}

	h.id_  = id;
	h.gen_ = 0;
	nodes.push_back({});
	return h;
}

void delete_handle(Handle h) {
	if(!is_valid_handle(h))
		return;
	free_handles.push_back(h.id_);

	nodes[h.id_].reset();
}

Node* get_node(Handle h) {
	if(is_valid_handle(h)) {
		return &nodes[h.id_];
	}

	return nullptr;
}

//

}

Handle Object::create_root(RootDesc desc) {
	Handle h  = create_handle();
	Node*  n  = get_node(h);
	n->frame_ = desc.frame_;

	roots.push_back(h.id_);
	return h;
}

Handle Object::create_rect(RectDesc desc) {
	Handle h = create_handle();

	return h;
}
