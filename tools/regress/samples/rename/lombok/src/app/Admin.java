package app;

public class Admin extends User {
    @Override
    public String getSecret() { return super.getSecret() + "!"; }
}
