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

bool is_dirty(Handle h) {
	auto const& node = nodes[h.id_];

	if(node.dirty_)
		return true;

	for(uint16_t id = node.first_; id != k_none; id = nodes[id].next_) {
		if(is_dirty({.id_ = id, .gen_ = nodes[id].gen_}))
			return true;
	}

	return false;
}


void set_dirty(Handle h, bool is_dirty) {
	Node* n = get_node(h);

	if(n->dirty_ == is_dirty) {
		return;
	}

	n->dirty_ = is_dirty;

	if(is_dirty) {
		for(uint16_t id = n->parent_; id != k_none; id = nodes[id].parent_) {
			nodes[id].dirty_ = true;
		}
		return;
	}

	// this node's children

	for(uint16_t id = n->first_; id != k_none; id =)


		for(uint16_t id = h.id_; id != k_none; id = nodes[id].parent_) {
			for(uint16_t id_ = nodes[id].first_; id_ != k_none; id_ = nodes[id_].next_) {

				if(nodes[id_].dirty_) {
					break;
				}



			}


			nodes[id].dirty_ = true;
		}

}

// layout

std::pair<float, float> measure(Handle h) {
	Node* n = get_node(h);

	if(n->layout_.size_mode_ == SizeMode::Fixed) {
		return {n->frame_.width_, n->frame_.height_};
	}
	if(n->layout_.size_mode_ == SizeMode::Fit) {

	}
}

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
