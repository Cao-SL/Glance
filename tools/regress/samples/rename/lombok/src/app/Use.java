package app;

import cfg.Conf;
import java.util.function.Function;

public class Use {
    void run(User u, Admin a, Other o, Named n, User b0) {
        String s = u.getLabel();
        u.setLabel(s + o.getLabel());
        Function<User, String> f = User::getLabel;
        a.getLabel();
        boolean q0 = b0.isAdmin(); User b = User.builder().label("x").id(3).isAdmin(q0).tag("t").tags(null).clearTags().build();
        u.getTags();
        boolean q = u.isAdmin() && u.isOpen();
        u.setAdmin(q);
        u.setOpen(q);
        a.getSecret();
        u.getSecret();
        u.setSize(u.getSize());
        u.getName();
        n.getName();
        u.toString();
        Conf c = new Conf().setTitle("a").setPlain(3);
        c.getTitle();
        c.getPlain();
        unknown.getLabel();
    }
    void more(Rec r, Pt p, Fluent f) {
        int k = r.count() + new Rec(1, "b").count();
        Rec w = r.withCount(3);
        Rec v = Rec.builder().count(1).text("x").build();
        int x = p.left() + p.right();
        f.bark(f.bark() + 1);
        Shop.make().sku("a").price(3).build();
    }
}
