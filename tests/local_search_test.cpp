#include "search.hpp"

#include <stdexcept>

void test_local_search() {
    using booking::interpret_local;
    using Action = booking::Selection::Action;
    for (const auto* phrase :
         {"хочу на керамику втроём", "ХОТИМ НА КЕРАМИКУ ВТРОЁМ!",
          "запишите нас на мастер-класс по керамике, нас трое", "хотим на керамику, 3 участника",
          "керамика на три человека", "керамика на троих"}) {
        auto result = interpret_local(phrase);
        if (result.action != Action::search || result.party_size != 3)
            throw std::runtime_error("Ceramics search cannot resolve a group of three");
    }
    if (interpret_local("хотим вдвоем на керамику").party_size != 2 ||
        interpret_local("керамика на восемь человек").party_size != 8)
        throw std::runtime_error("Ceramics search did not resolve the requested group size");
    for (const auto* phrase :
         {"керамика", "плавание втроем", "не хочу на керамику втроем",
          "хочу на керамику втроём завтра", "керамика на троих до 3000", "керамика 5",
          "керамика втроём или вдвоём", "керамика втроем в 17:00", "", "\xD0",
          "\xD0"
          "12",
          "керамика🎉 втроём", "керамика\vтрое"}) {
        if (interpret_local(phrase).action != Action::clarify)
            throw std::runtime_error("Ceramics search accepted an unsupported request");
    }
    if (interpret_local(std::string(481, ' ')).action != Action::clarify)
        throw std::runtime_error("Oversized search input was accepted");
}
