#include <common/rbtree.h>

// The rules which keep the longest path at most twice as long as the shortest:
// the root is black, a red node has no red child, and every path from a node down
// to a missing child passes the same number of black nodes. Missing children count
// as black.

static bool is_red(const struct rb_node* node) {
  return node != NULL && node->red;
}

// Put another node, or nothing, where a node is attached to its parent.
static void replace(struct rb_tree* tree, struct rb_node* node,
                    struct rb_node* replacement) {
  struct rb_node* parent = node->parent;
  if (parent == NULL) {
    tree->root = replacement;
  } else {
    parent->child[parent->child[1] == node] = replacement;
  }
  if (replacement != NULL) {
    replacement->parent = parent;
  }
}

static void set_child(struct rb_node* node, bool side, struct rb_node* child) {
  node->child[side] = child;
  if (child != NULL) {
    child->parent = node;
  }
}

// Move a node down to the given side, so that its child on the other side takes
// its place. This keeps the order, and what is above them sees no difference.
static void rotate(struct rb_tree* tree, struct rb_node* node, bool side) {
  struct rb_node* top = node->child[!side];
  replace(tree, node, top);
  set_child(node, !side, top->child[side]);
  set_child(top, side, node);
  if (tree->update != NULL) {
    tree->update(node);
    tree->update(top);
  }
}

void rb_changed(struct rb_tree* tree, struct rb_node* node) {
  if (tree->update != NULL) {
    for (; node != NULL; node = node->parent) {
      tree->update(node);
    }
  }
}

void rb_insert(struct rb_tree* tree, struct rb_node* node) {
  struct rb_node* parent = NULL;
  struct rb_node** link = &tree->root;
  while (*link != NULL) {
    parent = *link;
    link = &parent->child[node->key > parent->key];
  }
  node->child[0] = NULL;
  node->child[1] = NULL;
  node->parent = parent;
  node->red = true;
  *link = node;
  rb_changed(tree, node);

  // Only the rule about red nodes can be broken, between node and its parent.
  while (is_red(node->parent)) {
    parent = node->parent;
    struct rb_node* grandparent = parent->parent;  // As the root is black.
    bool side = grandparent->child[1] == parent;
    struct rb_node* uncle = grandparent->child[!side];
    if (is_red(uncle)) {
      parent->red = false;
      uncle->red = false;
      grandparent->red = true;
      node = grandparent;
      continue;
    }
    if (parent->child[!side] == node) {
      rotate(tree, parent, side);
      parent = node;
    }
    parent->red = false;
    grandparent->red = true;
    rotate(tree, grandparent, !side);
    break;
  }
  tree->root->red = false;
}

// Paths through node, a child of parent, have one black node too few. The node
// may be missing.
static void fix_removal(struct rb_tree* tree, struct rb_node* node,
                        struct rb_node* parent) {
  while (parent != NULL && !is_red(node)) {
    // The sibling exists, as its paths have more black nodes than none.
    bool side = parent->child[1] == node;
    struct rb_node* sibling = parent->child[!side];
    if (sibling->red) {
      sibling->red = false;
      parent->red = true;
      rotate(tree, parent, side);
      sibling = parent->child[!side];
    }
    if (!is_red(sibling->child[0]) && !is_red(sibling->child[1])) {
      // Take one from the sibling's paths too, and move the problem up.
      sibling->red = true;
      node = parent;
      parent = node->parent;
      continue;
    }
    if (!is_red(sibling->child[!side])) {
      sibling->child[side]->red = false;
      sibling->red = true;
      rotate(tree, sibling, !side);
      sibling = parent->child[!side];
    }
    sibling->red = parent->red;
    parent->red = false;
    sibling->child[!side]->red = false;
    rotate(tree, parent, side);
    return;
  }
  if (node != NULL) {
    node->red = false;
  }
}

void rb_remove(struct rb_tree* tree, struct rb_node* node) {
  // The place which loses a node, and what is there afterwards.
  struct rb_node* parent;
  struct rb_node* child;
  bool lost_red;
  if (node->child[0] == NULL || node->child[1] == NULL) {
    child = node->child[node->child[0] == NULL];
    parent = node->parent;
    lost_red = node->red;
    replace(tree, node, child);
  } else {
    // The next node has no left child, so take it out and put it here instead.
    struct rb_node* next = node->child[1];
    while (next->child[0] != NULL) {
      next = next->child[0];
    }
    child = next->child[1];
    parent = next->parent;
    lost_red = next->red;
    if (parent == node) {
      parent = next;
    } else {
      replace(tree, next, child);
      set_child(next, 1, node->child[1]);
    }
    set_child(next, 0, node->child[0]);
    next->red = node->red;
    replace(tree, node, next);
  }
  rb_changed(tree, parent);
  if (!lost_red) {
    fix_removal(tree, child, parent);
  }
}

struct rb_node* rb_find(const struct rb_tree* tree, uintptr_t key) {
  struct rb_node* node = tree->root;
  while (node != NULL && node->key != key) {
    node = node->child[key > node->key];
  }
  return node;
}

struct rb_node* rb_find_last(const struct rb_tree* tree, uintptr_t key) {
  struct rb_node* best = NULL;
  struct rb_node* node = tree->root;
  while (node != NULL) {
    if (node->key <= key) {
      best = node;
      node = node->child[1];
    } else {
      node = node->child[0];
    }
  }
  return best;
}

struct rb_node* rb_first(const struct rb_tree* tree) {
  struct rb_node* node = tree->root;
  while (node != NULL && node->child[0] != NULL) {
    node = node->child[0];
  }
  return node;
}

struct rb_node* rb_next(const struct rb_node* node) {
  if (node->child[1] != NULL) {
    struct rb_node* next = node->child[1];
    while (next->child[0] != NULL) {
      next = next->child[0];
    }
    return next;
  }
  // Up to the first one which this is to the left of.
  while (node->parent != NULL && node->parent->child[1] == node) {
    node = node->parent;
  }
  return node->parent;
}
