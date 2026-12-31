/*
 * hakios libstdc++.6.dylib (2026-12-07): the 28 functions of Apple's old GNU libstdc++ (GCC 4.2 ABI) that PUBG MOBILE
 * (ShadowTrackerExtra) binds and that libc++/libc++abi do not have (the rest of the library re-exports libc++ and libc++abi).
 * Listed by installerd's pubgprobe from the game's bind opcodes. The game inlines parts of these classes, so the memory
 * layout is the old library's exactly:
 *   std::string / std::wstring (copy-on-write): one pointer _M_p to the characters; in front of them a _Rep of
 *     { size_t length; size_t capacity; int refcount; } (24 bytes). refcount -1 = leaked (unshareable), 0 = one owner,
 *     n > 0 = n + 1 owners. The empty string is one static _Rep that is never freed.
 *   _Rb_tree_node_base: { int color (red 0, black 1); node *parent, *left, *right; }; the header node's parent is the
 *     root, left the leftmost, right the rightmost.
 * Written from the documented algorithms; names given with asm labels so no C++ name of ours collides with libc++.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include <new>
#include <stdexcept>

extern "C" {

struct Rep {
	size_t length;
	size_t capacity;
	int refcount;
};
static_assert(sizeof(Rep) == 24, "old libstdc++ _Rep is 24 bytes");

/* the empty reps (with room for a terminator of either width), never freed */
static struct { Rep r; uint32_t term[2]; } empty_c, empty_w;

static inline Rep *rep_of(const void *data) { return (Rep *)((char *)data - sizeof(Rep)); }
static inline char *refdata(Rep *r) { return (char *)(r + 1); }

/* _S_create: room for CAP characters of WIDTH bytes (+ terminator); refcount 0, length unset */
static Rep *rep_create(size_t cap, size_t old_cap, size_t width)
{
	if (cap > old_cap && cap < 2 * old_cap) cap = 2 * old_cap;
	Rep *r = (Rep *)::operator new(sizeof(Rep) + (cap + 1) * width);
	r->capacity = cap;
	r->refcount = 0;
	return r;
}

static inline Rep *empty_rep(size_t width) { return width == 1 ? &empty_c.r : &empty_w.r; }

static void rep_set_length(Rep *r, size_t n, size_t width)
{
	if (r == empty_rep(width)) return;
	r->refcount = 0;
	r->length = n;
	memset(refdata(r) + n * width, 0, width);
}

static void rep_dispose(Rep *r, size_t width)
{
	if (r == empty_rep(width)) return;
	if (__atomic_fetch_add(&r->refcount, -1, __ATOMIC_ACQ_REL) <= 0) ::operator delete(r);
}

/* a unique copy of R's characters */
static char *rep_clone(Rep *r, size_t width)
{
	if (r->length == 0) return refdata(empty_rep(width));
	Rep *n = rep_create(r->length, 0, width);
	memcpy(refdata(n), refdata(r), r->length * width);
	rep_set_length(n, r->length, width);
	return refdata(n);
}

/* _M_grab: share R (count one more owner) or, if it is leaked, copy it */
static char *rep_grab(Rep *r, size_t width)
{
	if (r->refcount < 0) return rep_clone(r, width);
	if (r != empty_rep(width)) __atomic_fetch_add(&r->refcount, 1, __ATOMIC_RELAXED);
	return refdata(r);
}

static char *construct(const void *s, size_t n, size_t width)
{
	if (n == 0) return refdata(empty_rep(width));
	Rep *r = rep_create(n, 0, width);
	memcpy(refdata(r), s, n * width);
	rep_set_length(r, n, width);
	return refdata(r);
}

/* _M_leak: before handing out a mutable iterator, make the string unique and unshareable */
static char *leak(char **p, size_t width)
{
	Rep *r = rep_of(*p);
	if (r->refcount >= 0 && r != empty_rep(width)) {
		if (r->refcount > 0) {
			char *c = rep_clone(r, width);
			rep_dispose(r, width);
			*p = c;
			r = rep_of(c);
		}
		if (r != empty_rep(width)) r->refcount = -1;
	}
	return *p;
}

/* ---- std::allocator<char>, std::allocator<wchar_t>: empty classes ---- */
void *gnu_alloc_c_ctor(void *self) __asm__("__ZNSaIcEC1Ev");
void *gnu_alloc_c_ctor(void *self) { return self; }
void gnu_alloc_c_dtor(void *self) __asm__("__ZNSaIcED1Ev");
void gnu_alloc_c_dtor(void *) {}
void *gnu_alloc_w_ctor(void *self) __asm__("__ZNSaIwEC1Ev");
void *gnu_alloc_w_ctor(void *self) { return self; }
void gnu_alloc_w_dtor(void *self) __asm__("__ZNSaIwED1Ev");
void gnu_alloc_w_dtor(void *) {}

/* ---- std::string (std::basic_string<char>, "Ss") ---- */
Rep *gnu_s_empty_rep(void) __asm__("__ZNSs12_S_empty_repEv");
Rep *gnu_s_empty_rep(void) { return &empty_c.r; }

char *gnu_rep_refdata(Rep *self) __asm__("__ZNSs4_Rep10_M_refdataEv");
char *gnu_rep_refdata(Rep *self) { return refdata(self); }

void gnu_rep_set_length(Rep *self, size_t n) __asm__("__ZNSs4_Rep26_M_set_length_and_sharableEm");
void gnu_rep_set_length(Rep *self, size_t n) { rep_set_length(self, n, 1); }

Rep *gnu_rep_create(size_t cap, size_t old_cap, const void *alloc) __asm__("__ZNSs4_Rep9_S_createEmmRKSaIcE");
Rep *gnu_rep_create(size_t cap, size_t old_cap, const void *) { return rep_create(cap, old_cap, 1); }

void *gnu_alloc_hider(char **self, char *p, const void *alloc) __asm__("__ZNSs12_Alloc_hiderC1EPcRKSaIcE");
void *gnu_alloc_hider(char **self, char *p, const void *) { *self = p; return self; }

void *gnu_s_ctor(char **self) __asm__("__ZNSsC1Ev");
void *gnu_s_ctor(char **self) { *self = refdata(&empty_c.r); return self; }

void *gnu_s_ctor_cstr(char **self, const char *s, const void *alloc) __asm__("__ZNSsC1EPKcRKSaIcE");
void *gnu_s_ctor_cstr(char **self, const char *s, const void *)
{
	if (s == NULL) throw std::logic_error("basic_string::_S_construct NULL not valid");
	*self = construct(s, strlen(s), 1);
	return self;
}

void *gnu_s_ctor_copy(char **self, char *const *other) __asm__("__ZNSsC1ERKSs");
void *gnu_s_ctor_copy(char **self, char *const *other) { *self = rep_grab(rep_of(*other), 1); return self; }

void gnu_s_dtor(char **self) __asm__("__ZNSsD1Ev");
void gnu_s_dtor(char **self) { rep_dispose(rep_of(*self), 1); }

const char *gnu_s_c_str(char *const *self) __asm__("__ZNKSs5c_strEv");
const char *gnu_s_c_str(char *const *self) { return *self; }

size_t gnu_s_length(char *const *self) __asm__("__ZNKSs6lengthEv");
size_t gnu_s_length(char *const *self) { return rep_of(*self)->length; }

int gnu_s_compare(char *const *self, char *const *other) __asm__("__ZNKSs7compareERKSs");
int gnu_s_compare(char *const *self, char *const *other)
{
	size_t a = rep_of(*self)->length, b = rep_of(*other)->length;
	int r = memcmp(*self, *other, a < b ? a : b);
	if (r != 0) return r;
	ptrdiff_t d = (ptrdiff_t)a - (ptrdiff_t)b;
	return d > INT32_MAX ? INT32_MAX : d < INT32_MIN ? INT32_MIN : (int)d;
}

void gnu_s_clear(char **self) __asm__("__ZNSs5clearEv");
void gnu_s_clear(char **self)
{
	Rep *r = rep_of(*self);
	if (r == &empty_c.r) return;
	if (r->refcount > 0) {
		rep_dispose(r, 1);
		*self = refdata(&empty_c.r);
	} else {
		rep_set_length(r, 0, 1);
	}
}

void *gnu_s_assign(char **self, char *const *other) __asm__("__ZNSsaSERKSs");
void *gnu_s_assign(char **self, char *const *other)
{
	if (rep_of(*self) != rep_of(*other)) {
		char *t = rep_grab(rep_of(*other), 1);
		rep_dispose(rep_of(*self), 1);
		*self = t;
	}
	return self;
}

void *gnu_s_assign_cstr(char **self, const char *s) __asm__("__ZNSsaSEPKc");
void *gnu_s_assign_cstr(char **self, const char *s)
{
	char *t = construct(s, strlen(s), 1);   /* first, so S may point into our own characters */
	rep_dispose(rep_of(*self), 1);
	*self = t;
	return self;
}

/* ---- std::wstring (std::basic_string<wchar_t>, wchar_t = 4 bytes) ---- */
void *gnu_w_ctor_cstr(char **self, const wchar_t *s, const void *alloc) __asm__("__ZNSbIwSt11char_traitsIwESaIwEEC1EPKwRKS1_");
void *gnu_w_ctor_cstr(char **self, const wchar_t *s, const void *)
{
	if (s == NULL) throw std::logic_error("basic_string::_S_construct NULL not valid");
	*self = construct(s, wcslen(s), sizeof(wchar_t));
	return self;
}

void gnu_w_dtor(char **self) __asm__("__ZNSbIwSt11char_traitsIwESaIwEED1Ev");
void gnu_w_dtor(char **self) { rep_dispose(rep_of(*self), sizeof(wchar_t)); }

wchar_t *gnu_w_begin(char **self) __asm__("__ZNSbIwSt11char_traitsIwESaIwEE5beginEv");
wchar_t *gnu_w_begin(char **self) { return (wchar_t *)leak(self, sizeof(wchar_t)); }

wchar_t *gnu_w_end(char **self) __asm__("__ZNSbIwSt11char_traitsIwESaIwEE3endEv");
wchar_t *gnu_w_end(char **self)
{
	wchar_t *p = (wchar_t *)leak(self, sizeof(wchar_t));
	return p + rep_of(p)->length;
}

/* ---- std::__throw_logic_error ---- */
void gnu_throw_logic_error(const char *what) __asm__("__ZSt19__throw_logic_errorPKc");
void gnu_throw_logic_error(const char *what) { throw std::logic_error(what); }

/* ---- red-black tree helpers (std::map, std::set) ---- */
enum { RED = 0, BLACK = 1 };
struct Node {
	int color;
	Node *parent, *left, *right;
};

Node *gnu_rb_increment(Node *x) __asm__("__ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base");
Node *gnu_rb_increment(Node *x)
{
	if (x->right) {
		x = x->right;
		while (x->left) x = x->left;
	} else {
		Node *y = x->parent;
		while (x == y->right) { x = y; y = y->parent; }
		if (x->right != y) x = y;
	}
	return x;
}

Node *gnu_rb_decrement(Node *x) __asm__("__ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base");
Node *gnu_rb_decrement(Node *x)
{
	if (x->color == RED && x->parent->parent == x) {
		x = x->right;   /* the header: end() - 1 = the rightmost */
	} else if (x->left) {
		Node *y = x->left;
		while (y->right) y = y->right;
		x = y;
	} else {
		Node *y = x->parent;
		while (x == y->left) { x = y; y = y->parent; }
		x = y;
	}
	return x;
}

static void rotate_left(Node *x, Node *&root)
{
	Node *y = x->right;
	x->right = y->left;
	if (y->left) y->left->parent = x;
	y->parent = x->parent;
	if (x == root) root = y;
	else if (x == x->parent->left) x->parent->left = y;
	else x->parent->right = y;
	y->left = x;
	x->parent = y;
}

static void rotate_right(Node *x, Node *&root)
{
	Node *y = x->left;
	x->left = y->right;
	if (y->right) y->right->parent = x;
	y->parent = x->parent;
	if (x == root) root = y;
	else if (x == x->parent->right) x->parent->right = y;
	else x->parent->left = y;
	y->right = x;
	x->parent = y;
}

void gnu_rb_insert(bool insert_left, Node *x, Node *p, Node *header)
    __asm__("__ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_");
void gnu_rb_insert(bool insert_left, Node *x, Node *p, Node *header)
{
	Node *&root = header->parent;
	x->parent = p;
	x->left = x->right = NULL;
	x->color = RED;
	if (insert_left) {
		p->left = x;
		if (p == header) { header->parent = x; header->right = x; }
		else if (p == header->left) header->left = x;
	} else {
		p->right = x;
		if (p == header->right) header->right = x;
	}
	while (x != root && x->parent->color == RED) {
		Node *xpp = x->parent->parent;
		if (x->parent == xpp->left) {
			Node *y = xpp->right;
			if (y && y->color == RED) {
				x->parent->color = BLACK; y->color = BLACK; xpp->color = RED; x = xpp;
			} else {
				if (x == x->parent->right) { x = x->parent; rotate_left(x, root); }
				x->parent->color = BLACK; xpp->color = RED; rotate_right(xpp, root);
			}
		} else {
			Node *y = xpp->left;
			if (y && y->color == RED) {
				x->parent->color = BLACK; y->color = BLACK; xpp->color = RED; x = xpp;
			} else {
				if (x == x->parent->left) { x = x->parent; rotate_right(x, root); }
				x->parent->color = BLACK; xpp->color = RED; rotate_left(xpp, root);
			}
		}
	}
	root->color = BLACK;
}

Node *gnu_rb_erase(Node *z, Node *header)
    __asm__("__ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_");
Node *gnu_rb_erase(Node *z, Node *header)
{
	Node *&root = header->parent, *&leftmost = header->left, *&rightmost = header->right;
	Node *y = z, *x = NULL, *x_parent = NULL;
	if (y->left == NULL) x = y->right;
	else if (y->right == NULL) x = y->left;
	else { y = y->right; while (y->left) y = y->left; x = y->right; }
	if (y != z) {   /* relink y in place of z; y is z's successor */
		z->left->parent = y;
		y->left = z->left;
		if (y != z->right) {
			x_parent = y->parent;
			if (x) x->parent = y->parent;
			y->parent->left = x;
			y->right = z->right;
			z->right->parent = y;
		} else {
			x_parent = y;
		}
		if (root == z) root = y;
		else if (z->parent->left == z) z->parent->left = y;
		else z->parent->right = y;
		y->parent = z->parent;
		int c = y->color; y->color = z->color; z->color = c;
		y = z;   /* y now points to the node actually removed */
	} else {
		x_parent = y->parent;
		if (x) x->parent = y->parent;
		if (root == z) root = x;
		else if (z->parent->left == z) z->parent->left = x;
		else z->parent->right = x;
		if (leftmost == z) {
			if (z->right == NULL) leftmost = z->parent;
			else { Node *m = x; while (m->left) m = m->left; leftmost = m; }
		}
		if (rightmost == z) {
			if (z->left == NULL) rightmost = z->parent;
			else { Node *m = x; while (m->right) m = m->right; rightmost = m; }
		}
	}
	if (y->color != RED) {
		while (x != root && (x == NULL || x->color == BLACK)) {
			if (x == x_parent->left) {
				Node *w = x_parent->right;
				if (w->color == RED) {
					w->color = BLACK; x_parent->color = RED; rotate_left(x_parent, root); w = x_parent->right;
				}
				if ((w->left == NULL || w->left->color == BLACK) && (w->right == NULL || w->right->color == BLACK)) {
					w->color = RED; x = x_parent; x_parent = x_parent->parent;
				} else {
					if (w->right == NULL || w->right->color == BLACK) {
						w->left->color = BLACK; w->color = RED; rotate_right(w, root); w = x_parent->right;
					}
					w->color = x_parent->color; x_parent->color = BLACK;
					if (w->right) w->right->color = BLACK;
					rotate_left(x_parent, root);
					break;
				}
			} else {
				Node *w = x_parent->left;
				if (w->color == RED) {
					w->color = BLACK; x_parent->color = RED; rotate_right(x_parent, root); w = x_parent->left;
				}
				if ((w->right == NULL || w->right->color == BLACK) && (w->left == NULL || w->left->color == BLACK)) {
					w->color = RED; x = x_parent; x_parent = x_parent->parent;
				} else {
					if (w->left == NULL || w->left->color == BLACK) {
						w->right->color = BLACK; w->color = RED; rotate_left(w, root); w = x_parent->left;
					}
					w->color = x_parent->color; x_parent->color = BLACK;
					if (w->left) w->left->color = BLACK;
					rotate_right(x_parent, root);
					break;
				}
			}
		}
		if (x) x->color = BLACK;
	}
	return y;
}

}   /* extern "C" */
