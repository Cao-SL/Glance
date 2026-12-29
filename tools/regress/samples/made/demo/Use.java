package demo;

class Use {
    String run(User u) {
        u.setActive(true);
        User v = User.builder().name("a").id(1).build().withId(2);
        return u.getName() + v.isActive();
    }
}
