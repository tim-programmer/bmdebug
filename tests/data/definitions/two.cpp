#include "shared.h"
struct hidden { int secret; int count; };            // D hidden.secret
static hidden store = {4, 5};
hidden *g_hidden = &store;                           // D g_hidden
static int same = 2;                                 // D same in two.cpp
__attribute__((noinline)) static int helper(int x)   // D helper in two.cpp
{
    return x + same;                                 // U helper two
}
namespace app {
struct Base { int inherited = 1; };                  // D inherited
class Filter : public Base {
public:
    int step(int in);
    int m_state = 0;                                 // D m_state
};
__attribute__((noinline)) int Filter::step(int in)   // D step
{
    m_state += in + inherited;                       // U step
    return m_state;
}
Filter g_filter;                                     // D g_filter
}
int shared_function(int value)                       // D shared_function
{
    return helper(value) + app::g_filter.step(value) + app::g_filter.inherited + g_hidden->secret; // U shared
}
