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
    const auto initial =
        interpret_local("Хотим втроём с ребёнком в субботу после 16:00, до 6 000 ₽ на всех");
    if (initial.action != Action::clarify ||
        initial.clarification != booking::Selection::Clarification::age ||
        initial.party_size != 3 || initial.budget_kopecks != 600000 || initial.weekday != 6 ||
        initial.not_before != "16:00")
        throw std::runtime_error("Child request did not retain its conditions while asking age");
    const auto answered = interpret_local(
        "Хотим втроём с ребёнком в субботу после 16:00, до 6 000 ₽ на всех Ему восемь");
    if (answered.action != Action::search || answered.party_size != 3 || answered.child_age != 8 ||
        answered.budget_kopecks != 600000 || answered.weekday != 6 ||
        answered.not_before != "16:00")
        throw std::runtime_error("Age answer did not complete the saved request");
    const auto constrained = interpret_local("керамика на троих до 3000 в 17:00");
    if (constrained.action != Action::search || constrained.budget_kopecks != 300000 ||
        constrained.time != "17:00")
        throw std::runtime_error("Local search lost budget or exact time");
    for (const auto* phrase :
         {"керамика", "плавание втроем", "не хочу на керамику втроем",
          "хочу на керамику втроём завтра", "керамика 5", "керамика втроём или вдвоём", "", "\xD0",
          "\xD0"
          "12",
          "керамика🎉 втроём", "керамика\vтрое"}) {
        if (interpret_local(phrase).action != Action::clarify)
            throw std::runtime_error("Ceramics search accepted an unsupported request");
    }
    if (interpret_local(std::string(481, ' ')).action != Action::clarify)
        throw std::runtime_error("Oversized search input was accepted");
}
