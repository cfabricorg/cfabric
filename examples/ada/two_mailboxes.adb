with Ada.Text_IO; use Ada.Text_IO;

procedure Two_Mailboxes is
   protected type Mailbox is
      entry Send (Value : Integer);
      entry Receive (Value : out Integer);
      function Count return Natural;
   private
      Full : Boolean := False;
      Item : Integer := 0;
      Delivered : Natural := 0;
   end Mailbox;

   protected body Mailbox is
      entry Send (Value : Integer) when not Full is
      begin
         Item := Value;
         Full := True;
      end Send;

      entry Receive (Value : out Integer) when Full is
      begin
         Value := Item;
         Full := False;
         Delivered := Delivered + 1;
      end Receive;

      function Count return Natural is
      begin
         return Delivered;
      end Count;
   end Mailbox;

   Requests, Replies : Mailbox;

   task Worker;
   task body Worker is
      Request : Integer;
   begin
      loop
         Requests.Receive (Request);
         exit when Request = 0;
         Replies.Send (Request * 2);
      end loop;
      Put_Line ("Requests " & Natural'Image (Requests.Count));
      Put_Line ("Replies " & Natural'Image (Replies.Count));
   end Worker;

   Reply, Sum : Integer := 0;
begin
   for I in 1 .. 1000 loop
      Requests.Send (I);
      Replies.Receive (Reply);
      Sum := Sum + Reply;
   end loop;
   Put_Line ("Sum " & Integer'Image (Sum));
   Requests.Send (0); -- Stop the worker without requesting a reply.
end Two_Mailboxes;
