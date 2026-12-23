#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A red-black tree of nodes embedded in other structures, ordered by unique keys.
// Every function takes a number of steps which grows with the logarithm of the
// number of nodes, except that rb_next takes about two on average when stepping
// through all of them. Callers do their own locking.

struct rb_node {
  uintptr_t key;  // Set before inserting, and not changed until removed.
  // The rest is private, but a search can follow the children. The left one is
  // first.
  struct rb_node* child[2];
  struct rb_node* parent;
  bool red;
};

struct rb_tree {
  struct rb_node* root;
  // Optional. Recalculates what a node records about itself and everything below
  // it, from its own values and those of its children.
  void (*update)(struct rb_node* node);
};

// The key must not be in the tree yet.
void rb_insert(struct rb_tree* tree, struct rb_node* node);
void rb_remove(struct rb_tree* tree, struct rb_node* node);
// Call the update function for a node whose own values have changed, and for those
// above it.
void rb_changed(struct rb_tree* tree, struct rb_node* node);

// These return NULL if there is no such node.
struct rb_node* rb_find(const struct rb_tree* tree, uintptr_t key);
// The last node whose key is at most the given one.
struct rb_node* rb_find_last(const struct rb_tree* tree, uintptr_t key);
struct rb_node* rb_first(const struct rb_tree* tree);
struct rb_node* rb_next(const struct rb_node* node);
